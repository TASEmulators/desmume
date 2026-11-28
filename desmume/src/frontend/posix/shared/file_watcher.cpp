#include "file_watcher.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------- backends */

/* __has_include is C++17 but clang, gcc (>= 5) and MSVC all accept it in
 * C++14 mode as an extension, so guard the probe itself. */
#if !defined(DESMUME_FILE_WATCHER_FORCE_POLL)
#  if defined(__has_include)
#    if __has_include(<sys/inotify.h>)
#      define DESMUME_HAVE_INOTIFY 1
#    elif __has_include(<sys/event.h>)
#      define DESMUME_HAVE_KQUEUE 1
#    endif
#  elif defined(__linux__)
#    define DESMUME_HAVE_INOTIFY 1
#  elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
        defined(__OpenBSD__) || defined(__DragonFly__)
#    define DESMUME_HAVE_KQUEUE 1
#  endif
#endif

#if defined(DESMUME_HAVE_INOTIFY)
#  include <poll.h>
#  include <sys/inotify.h>
#elif defined(DESMUME_HAVE_KQUEUE)
#  include <sys/event.h>
#  include <sys/time.h>
#endif

namespace
{

/* Everything about a file that changes when it is saved.  inode + size +
 * nanosecond mtime catches a rename-into-place (new inode), a truncating write
 * (new size) and an equal-size rewrite (new mtime). */
struct FileStamp
{
	bool valid;
	dev_t dev;
	ino_t ino;
	off_t size;
	time_t sec;
	long nsec;
};

FileStamp
stamp_path(const std::string &path)
{
	FileStamp stamp;
	stamp.valid = false;
	stamp.dev = 0;
	stamp.ino = 0;
	stamp.size = 0;
	stamp.sec = 0;
	stamp.nsec = 0;

	struct stat st;
	if (stat(path.c_str(), &st) != 0)
	{
		return stamp;
	}

	stamp.valid = true;
	stamp.dev = st.st_dev;
	stamp.ino = st.st_ino;
	stamp.size = st.st_size;
#if defined(__APPLE__)
	stamp.sec = st.st_mtimespec.tv_sec;
	stamp.nsec = st.st_mtimespec.tv_nsec;
#else
	stamp.sec = st.st_mtim.tv_sec;
	stamp.nsec = st.st_mtim.tv_nsec;
#endif
	return stamp;
}

bool
stamp_equal(const FileStamp &a, const FileStamp &b)
{
	if (a.valid != b.valid)
	{
		return false;
	}
	if (!a.valid)
	{
		return true;
	}
	return (a.dev == b.dev) && (a.ino == b.ino) && (a.size == b.size) &&
	       (a.sec == b.sec) && (a.nsec == b.nsec);
}

void
split_path(const std::string &path, std::string *directory, std::string *basename)
{
	const size_t slash = path.rfind('/');
	if (slash == std::string::npos)
	{
		*directory = ".";
		*basename = path;
		return;
	}

	*directory = path.substr(0, slash);
	if (directory->empty())
	{
		*directory = "/";
	}
	*basename = path.substr(slash + 1);
}

#if defined(DESMUME_HAVE_KQUEUE)
/* O_EVTONLY (macOS) opens a descriptor that is only good for event watching
 * and needs no read permission on the file; the BSDs do not have it. */
int
open_for_watch(const std::string &path)
{
#if defined(O_EVTONLY)
	return open(path.c_str(), O_EVTONLY);
#else
	return open(path.c_str(), O_RDONLY | O_NONBLOCK);
#endif
}

/* Open the file and register it, returning the descriptor or -1.  Registering
 * before the first kevent() matters: a watch armed after the first wait would
 * miss every save made during that first 500 ms. */
int
kqueue_watch_file(int kq, const std::string &path)
{
	const int fd = open_for_watch(path);
	if (fd < 0)
	{
		return -1;
	}

	struct kevent change;
	EV_SET(&change, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
	       NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB |
	       NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE,
	       0, NULL);
	if (kevent(kq, &change, 1, NULL, 0, NULL) != 0)
	{
		close(fd);
		return -1;
	}

	return fd;
}
#endif

} /* namespace */

/* ---------------------------------------------------------------- public */

FileWatcher::FileWatcher()
	: callback_(NULL), callback_data_(NULL), running_(false)
{
}

FileWatcher::~FileWatcher()
{
	Stop();
}

void
FileWatcher::Start(const std::string &path, Callback on_change, void *user_data)
{
	if (path.empty())
	{
		Stop();
		return;
	}

	/* The consoles call Start() from every keystroke of the path entry, so a
	 * watch that is already in place must not be torn down. */
	if (IsWatching(path))
	{
		callback_ = on_change;
		callback_data_ = user_data;
		return;
	}

	Stop();

	path_ = path;
	split_path(path_, &directory_, &basename_);
	callback_ = on_change;
	callback_data_ = user_data;
	running_.store(true);
	thread_ = std::thread(&FileWatcher::ThreadMain, this);
}

void
FileWatcher::Stop()
{
	if (!thread_.joinable())
	{
		return;
	}

	running_.store(false);
	/* Every backend wakes at least every 500 ms, so the join is bounded. */
	thread_.join();
	path_.clear();
	directory_.clear();
	basename_.clear();
}

bool
FileWatcher::IsWatching(const std::string &path) const
{
	return thread_.joinable() && (path_ == path);
}

const char *
FileWatcher::BackendName()
{
#if defined(DESMUME_HAVE_INOTIFY)
	return "inotify";
#elif defined(DESMUME_HAVE_KQUEUE)
	return "kqueue";
#else
	return "poll";
#endif
}

/* --------------------------------------------------------------- workers */

void
FileWatcher::ThreadMain()
{
#if defined(DESMUME_HAVE_INOTIFY)

	/* Watch the directory, not the file: an editor saving by rename replaces
	 * the inode, and a watch on the old inode would stop reporting anything
	 * after the first save.  The event name then tells us which entry moved. */
	const int ifd = inotify_init();
	if (ifd < 0)
	{
		return;
	}

	const int wd = inotify_add_watch(ifd, directory_.c_str(),
	                                 IN_CLOSE_WRITE | IN_MOVED_TO);
	if (wd < 0)
	{
		close(ifd);
		return;
	}

	char buffer[4096] __attribute__((aligned(__alignof__(struct inotify_event))));

	while (running_.load())
	{
		struct pollfd pfd;
		pfd.fd = ifd;
		pfd.events = POLLIN;
		pfd.revents = 0;

		const int ready = poll(&pfd, 1, 500);
		if (!running_.load())
		{
			break;
		}
		if (ready <= 0)
		{
			continue;
		}

		const ssize_t length = read(ifd, buffer, sizeof(buffer));
		if (length <= 0)
		{
			continue;
		}

		bool hit = false;
		for (const char *p = buffer; p < buffer + length; )
		{
			const struct inotify_event *event =
				reinterpret_cast<const struct inotify_event *>(p);
			if ((event->len > 0) && (basename_ == event->name))
			{
				hit = true;
			}
			p += sizeof(struct inotify_event) + event->len;
		}

		/* One reload per wakeup even if the save produced two events. */
		if (hit && (callback_ != NULL))
		{
			callback_(callback_data_);
		}
	}

	inotify_rm_watch(ifd, wd);
	close(ifd);

#elif defined(DESMUME_HAVE_KQUEUE)

	const int kq = kqueue();
	if (kq < 0)
	{
		return;
	}

	struct FileStamp last = stamp_path(path_);
	int fd = kqueue_watch_file(kq, path_);

	while (running_.load())
	{
		struct kevent event;
		struct timespec timeout;
		timeout.tv_sec = 0;
		timeout.tv_nsec = 500000000;

		/* kevent() also honours the timeout when nothing is registered, which
		 * is the case while the file is missing, so this single call both
		 * waits for a vnode event and paces the re-stat. */
		const int count = kevent(kq, NULL, 0, &event, 1, &timeout);
		if (!running_.load())
		{
			break;
		}

		if (count > 0)
		{
			const bool lost = ((event.flags & EV_ERROR) != 0) ||
			                  ((event.fflags & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE)) != 0);
			if (lost && (fd >= 0))
			{
				close(fd);
				fd = -1;
			}
		}

		/* Register the file itself: a kqueue watch on the directory only fires
		 * for create/delete, so an in-place write would be missed.  Re-opening
		 * here is also how a file that an editor replaced gets picked up. */
		if (fd < 0)
		{
			fd = kqueue_watch_file(kq, path_);
		}

		const FileStamp now = stamp_path(path_);
		if (!stamp_equal(last, now))
		{
			last = now;
			if (callback_ != NULL)
			{
				callback_(callback_data_);
			}
		}
	}

	if (fd >= 0)
	{
		close(fd);
	}
	close(kq);

#else

	/* Neither event API: poll the path.  Slower to notice a save (up to
	 * 500 ms) but builds anywhere, which is the point of the fallback. */
	struct FileStamp last = stamp_path(path_);

	while (running_.load())
	{
		struct timespec interval;
		interval.tv_sec = 0;
		interval.tv_nsec = 500000000;
		nanosleep(&interval, NULL);

		if (!running_.load())
		{
			break;
		}

		const FileStamp now = stamp_path(path_);
		if (!stamp_equal(last, now))
		{
			last = now;
			if (callback_ != NULL)
			{
				callback_(callback_data_);
			}
		}
	}

#endif
}
