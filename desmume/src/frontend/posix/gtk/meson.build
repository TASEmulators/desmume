dep_gtk3 = dependency('gtk+-3.0', version: '>=3.24')
dep_x11 = dependency('x11')

gtk_dependencies = dependencies + [dep_gtk3, dep_x11]

gnome = import('gnome')

gresource = gnome.compile_resources(
  'gresource', 'desmume.gresource.xml',
)

desmume_src = [
  '../shared/avout_flac.cpp',
  '../shared/avout_pipe_base.cpp',
  '../shared/avout_x264.cpp',
  '../shared/ctrlssdl.cpp',
  # inotify / kqueue / stat-poll watcher, shared with GTK4 (Lua console reload).
  '../shared/file_watcher.cpp',
  '../shared/sndsdl.cpp',
  # RAM Watch / RAM Search core, shared with the Windows and Cocoa frontends.
  '../../shared/ram_debug_core.cpp',
  '../../shared/ramwatch_core.cpp',
  '../../shared/ram_search_core.cpp',
  # Memory Viewer region/read/write/breakpoint layer, shared with GTK4,
  # Windows and Cocoa.
  '../../shared/memory_viewer_core.cpp',
  # Play/Record Movie dialogs: header parsing, desync assessment, comment
  # rewriting and name/RTC helpers, shared with Windows and Cocoa.
  '../../shared/movie_info_core.cpp',
  # Disassembler view model, shared with the Windows and Cocoa frontends.
  '../../shared/disassembly_core.cpp',
  'config.cpp',
  'desmume.cpp',
  'dToolsList.cpp',
  'pathsettings.cpp',
  'tools/ioregsView.cpp',
  'tools/ramWatch.cpp',
  'tools/ramSearch.cpp',
  'tools/memoryViewer.cpp',
  'tools/disassembler.cpp',
  'tools/moviePlay.cpp',
  'tools/movieRecord.cpp',
  'utilsGTK.cpp',
  'cheatsGTK.cpp',
  'main.cpp',
  gresource,
]

desmume_src += ['tools/luaScriptConsole.cpp']

if ffmpeg_recording
  desmume_src += ['../shared/avout_ffmpeg.cpp']
  gtk_dependencies += [
    dep_libavcodec,
    dep_libavformat,
    dep_libavutil,
    dep_libswscale,
    dep_libswresample,
  ]
endif

if get_option('glx') and dep_gl.found()
  desmume_src += [
    '../shared/glx_3Demu.cpp',
  ]
elif get_option('egl') and dep_egl.found()
  desmume_src += [
    '../shared/egl_3Demu.cpp',
  ]
else
  desmume_src += [
    '../shared/sdl_3Demu.cpp',
  ]
endif

# TODO: why do we have to redeclare it here with one more fs level?
includes = include_directories(
  '../../../../src',
  '../../../../src/libretro-common/include',
  '../../../../src/frontend',
  '../../../../src/frontend/windows/agg/include',
  '../../../../src/frontend/windows/agg/font_freetype',
)

executable('desmume',
  desmume_src,
  dependencies: gtk_dependencies,
  include_directories: includes,
  link_with: libdesmume,
  cpp_args: ['-DGTK_DISABLE_DEPRECATED'],
  install: true,
)

install_data('org.desmume.DeSmuME.desktop', install_dir: join_paths(get_option('datadir'), 'applications'))
install_data('org.desmume.DeSmuME.metainfo.xml', install_dir: join_paths(get_option('datadir'), 'metainfo'))
install_data('org.desmume.DeSmuME.svg', install_dir: join_paths(get_option('datadir'), 'icons', 'hicolor', 'scalable', 'apps'))
install_man('doc/desmume.1')
