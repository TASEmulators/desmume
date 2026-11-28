/* Portable "tell me when this file was saved" watcher.
 *
 * The GTK3/GTK4 Lua consoles reload the running script when the file changes,
 * which on Windows is FindFirstChangeNotification.  The POSIX side had a hard
 * inotify dependency, so neither frontend could even build on macOS.  This
 * header picks a backend at compile time:
 *
 *   inotify   when <sys/inotify.h> exists (Linux)
 *   kqueue    when <sys/event.h> exists instead (macOS, FreeBSD, NetBSD, ...)
 *   poll      when neither exists: a 500 ms stat() of the path
 *
 * Define DESMUME_FILE_WATCHER_FORCE_POLL to exercise the fallback on a system
 * that does have one of the event APIs.
 *
 * What counts as "saved":
 *   - inotify watches the *directory* and matches the file name, so writing a
 *     temp file and renaming it over the original (what most editors do) is
 *     reported just like an in-place write;
 *   - kqueue watches the file's own vnode for writes and re-stats the path on
 *     every wakeup, which also catches the rename-into-place case and a file
 *     that was deleted and recreated.
 * A burst of writes may report more than once; callers debounce if they care.
 */
#ifndef DESMUME_GTK_FILE_WATCHER_H
#define DESMUME_GTK_FILE_WATCHER_H

#include <atomic>
#include <string>
#include <thread>

class FileWatcher
{
public:
	/* Called on the watcher thread, so the callback must be thread-safe and
	 * has to marshal itself onto the UI thread (the Lua consoles post a
	 * g_idle_add).  It is never called after Stop() returns. */
	typedef void (*Callback)(void *user_data);

	FileWatcher();
	~FileWatcher();

	/* Start watching `path`.  Watching a path that is already being watched is
	 * a no-op, which matters because the consoles call this on every keystroke
	 * of the path entry.  An empty path stops the watcher. */
	void Start(const std::string &path, Callback on_change, void *user_data);
	void Stop();

	bool IsWatching(const std::string &path) const;
	const std::string &WatchedPath() const { return path_; }

	/* "inotify", "kqueue" or "poll" -- for diagnostics. */
	static const char *BackendName();

private:
	FileWatcher(const FileWatcher &);
	FileWatcher &operator=(const FileWatcher &);

	void ThreadMain();

	std::string path_;
	std::string directory_;
	std::string basename_;
	Callback callback_;
	void *callback_data_;
	std::atomic<bool> running_;
	std::thread thread_;
};

#endif
