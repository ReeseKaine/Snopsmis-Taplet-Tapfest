# Tapped Out PC port -- developer notes

Loader port: the game's own ARM64 code (`libscorpio-neon.so` + `libc++_shared.so` +
`libNimble.so` from the player's APK) runs through dynarmic (ARM64 -> x86-64 JIT). Guest
address == host address (fastmem base 0), so pointers pass straight through.

## Layout
- `src/cpu.*`        dynarmic wrapper: per-thread JITs (nested for host->guest callbacks),
                     host-call stubs (`SVC #n; RET`), `call_guest()`.
- `src/elf.*`        ARM64 .so loader (RELATIVE/ABS64/GLOB_DAT/JUMP_SLOT relocations).
- `src/host.h`       typed wrapper template for host functions (AAPCS64 args/results).
- `src/libc.cpp`     memory, strings, printf/scanf, numbers, wchar/locale, math, stdio, setjmp.
- `src/posix.cpp`    files (paths "/tsto/..." -> data folder), time, process, mmap, dl*;
                     close/read/write/fcntl/ioctl go to the virtual sockets first.
- `src/net.*`        virtual network: every host name resolves to 127.0.0.1, TCP sockets are
                     in-memory queues to a server thread (no real sockets are ever opened).
- `src/server.cpp`   the in-process game server: DLC files (--dlc), Mayhem (time, client config,
                     users, land/currency saves, tokens), EA account login (Nexus: probe,
                     connect/auth/token/tokeninfo, identity personas/links). Unknown requests are
                     saved to OUT/requests/. Saves: DATA/files/pc_save/, account: files/pc_account.txt.
- `src/proto.h`      tiny protobuf writer/parser. `src/crypto_small.h` SHA-256/HMAC/base64url (JWT).
- `src/regex.cpp`    regcomp/regexec on std::regex (BSD [[:<:]] / [[:>:]] -> \b).
- `src/debug_hooks.cpp` --debug-hooks: TSTO_HOOKS="off1,off2" logs hits of libscorpio-neon offsets
                     (never hook a PC-relative instruction: adr/adrp/b/bl/cbz/tbz/b.cond/ldr literal).
                     TSTO_HOOK_MEM=N also dumps 0x30 bytes (TSTO_HOOK_LEN=hex) at xN; TSTO_HOOK_MEM2="OFF:N" uses xN
                     for the hook at OFF only.
- `src/pthread.cpp`  threads, mutex/cond/rwlock (host objects behind the game's structs), keys.
- `src/zlib_host.cpp` zlib with LP64 z_stream conversion (zlib 1.3.1 in third_party).
- `src/gles.*`       SDL3 window + OpenGL ES 2 context; the 50 GL functions; glMapBufferOES emulated.
- `src/jni.*`        fake JNIEnv/JavaVM (all 233 functions), Java objects/strings/arrays.
- `src/jni_classes.cpp` the Java methods the game calls (ScorpioJavaUtils, SimpsonsActivity, Nimble...).
                     Unimplemented ones log "[jni] not implemented: ..." once.
- `src/main.cpp`     load order (c++_shared, Nimble + JNI_OnLoad, scorpio-neon + JNI_OnLoad),
                     BGAndroidInfo, the BGOGLESRenderer frame sequence, mouse -> touch.

## Data folder (`--data DIR`)
- `files/`  = Android's files dir: the APK's `assets/` copied in (core/, audio/, ...), as
              SimpsonsActivity.copyAssets does. prefs.txt = SharedPreferences.
- `base.apk` = the player's APK (appPath).
- `manifest_meta.txt` = the manifest's meta-data as key=value lines (ScorpioJNI.init string).
- Never commit or upload anything from the data folder (EA's files).

## Build / run (Linux)
    ./build.sh      (needs ~/tsto-build/dynarmic-linux: cmake -G Ninja third_party/dynarmic
                     -DDYNARMIC_FRONTENDS=A64 -DDYNARMIC_USE_BUNDLED_EXTERNALS=ON -DDYNARMIC_TESTS=OFF
                     -DBoost_INCLUDE_DIR=~/tsto-deps/boost_1_86_0)
    build/linux/tsto --lib LIBDIR --data DATADIR --dlc DLCDIR --out OUTDIR
                     [--hidden --frames N --shot F --size WxH --trace --debug-hooks]
    --hidden draws into an off-screen framebuffer (WSLg leaves a hidden window's buffer empty).

Debug environment variables: TSTO_JNI_LOG (class/method lookups, receivers, broadcasts),
TSTO_NIMBLE_VERBOSE (Nimble log level 100), TSTO_GL_DEBUG (clear colours, draw state, centre
pixel), TSTO_HOOKS, TSTO_OFFLINE (hasConnectivity false), TSTO_NULL_CHECK (guest backtrace when a
str*/mem* function gets a NULL first argument; memmove(NULL,NULL,0) is common and harmless).
Shims (on by default, each checks the code bytes of 4.69.5 first): TSTO_NO_FONT_SHIM,
TSTO_NO_BLANK_SHIM, TSTO_NO_PC_TIER, TSTO_NO_CORE_KEEP.

## Build / run (Windows, cross-built from WSL: ./build_win.sh)
- Needs `mingw-w64` (posix-thread compiler x86_64-w64-mingw32-g++-posix, GCC 13), cmake, ninja,
  SDL3 for Windows in third_party/sdl3-win. First run builds dynarmic into ~/tsto-build/dynarmic-win
  (toolchain file ~/tsto-build/mingw.cmake is written by the script).
- Output build/win: tsto.exe, tsto-launcher.exe, SDL3.dll, fonts/. Everything else is linked
  statically (only KERNEL32, msvcrt, WS2_32, synch api-set and SDL3.dll are imported). Both exes are
  GUI programs (-mwindows), stripped (-s), with a version block and a manifest that sets the UTF-8
  code page (so the narrow file functions take paths with accents/(TM)).
- xbyak patch (build-local, third_party/dynarmic/externals/xbyak/xbyak/xbyak_util.h ~1277): the
  CPU-topology code is skipped on MinGW (`#if defined(_WIN32) && !defined(__MINGW32__)`); MinGW's
  headers lack PROCESSOR_RELATIONSHIP::EfficiencyClass / CACHE_RELATIONSHIP::GroupMasks. dynarmic
  does not use that code. Re-apply if dynarmic is updated.
- Windows-only fixes: `h_errno` is a winsock macro (handler renamed h_errno_loc); ETIMEDOUT/ENOSYS/
  EILSEQ differ in MSVCRT, so the game gets bionic's numbers (B_* in host.h); /dev/urandom is
  emulated (libc++ random_device opens it); the guest heap is a small header allocator (block keeps
  its alignment through realloc; frees of foreign pointers are logged "[heap]" and ignored) because
  _aligned_realloc with another alignment corrupted the heap (exit 0xC0000374, seen as 116 in WSL).
- Race in net.cpp (fixed 2026-12-21): g_connect assigned VSock::conn (shared_ptr) while poll /
  read threads copied it; on Windows about 1 in 3 fresh installs died with 0xC0000374 during the
  parallel first DLC requests. conn is now made in socket() and never replaced; connected,
  nonblock and port are atomics.
- The real Windows crash (fixed 2026-12-21; 0xC0000374 / 0xC0000005 in about 1 of 3 fresh
  installs, up to 7 of 10 once threads were detached): guest worker threads ending, inside
  libstdc++'s thread-exit destructor runner ("run", called from winpthreads
  _pthread_cleanup_dest). MinGW keeps that destructor list in emutls storage, which can be freed
  first. Rule: no thread_local with a destructor in code that runs on guest or server threads
  (guest key values now live in HThread::keys; sym_for_addr uses a char buffer). Check:
  `x86_64-w64-mingw32-nm ~/tsto-build/obj-win/*.o | grep "U __cxa_thread_atexit"` must be empty.
  Also: host threads are detached at once and pthread_join waits on HThread::done; every host
  thread has its own HThread (before, all but guest threads shared main_thread's id).
  Verified: 10 of 10 fresh installs reach the title.
- Crash reports (Windows): unhandled exceptions and heap corruption (first-chance) are logged to
  tsto.log: code, address, thread role ("guest thread N", "server thread"), host stack as
  module+offset, and the game's ARM state when inside game code. Names:
  `x86_64-w64-mingw32-addr2line -f -C -e ~/tsto-build/obj-win/tsto-debug.exe 0x<0x140000000+offset>`
  (build_win.sh keeps that unstripped copy). Guest stacks have 64 KB no-access guard pages;
  guest heap blocks are rounded to 16 bytes with a 32-byte guard ("[heap] overrun" on free).
  "[thread] guest N start/end" lines log every guest thread with its host thread id.
- GL: native OpenGL ES 3.2 via WGL on the AMD driver, no ANGLE needed. Drivers without the ES
  profile (old Intel?) would need ANGLE's libEGL/libGLESv2 next to tsto.exe; not done.
- Verified 2026-12-21: APK import (path with (TM)), new profile, title, new town tutorial, save files,
  launcher PLAY -> game -> back ("Welcome back"), DLC scan of G: (5024 files).
- Launcher test mode (--test-frames) now keeps the launcher and the game hidden (--hidden, game
  --frames 300). While the game runs the launcher loop sleeps 100 ms (before: busy loop, 1 core).

## Release package
- dist/README.txt is the player README (source, LF, ~90 columns). build.sh copies it as is;
  build_win.sh writes it with CRLF. Both copy licences/ (dynarmic, fmt, mcl, xbyak, zydis,
  zycore, robin-map, zlib, SDL3, DejaVu). Boost is header-only and only credited (its licence
  needs no copy with binaries). No EA files go in the package; data/ and dlc/ are made by the
  launcher on the player's PC.

## Touch input (main.cpp touch_down/move/up, WheelPinch)
- BGCoreJNIBridge.pointerPressed/Released(x, y, pointerId), pointerMoved(x, y, prevX, prevY,
  pointerId): the order of SimpsonsActivity.onTouch (jadx). Until 2026-12-21 the port sent
  (0, x, y), so every click landed at x=0, y=mouseX: "tap anywhere" screens worked, exact buttons
  did not (this was likely the "EA form ignores clicks" problem). Verified: a click on the title's
  EA Login now opens menu 63; with the old order it started the game.
- Mouse wheel = pinch: fingers 0 and 1, 120 px either side of the pointer, x1.2 distance per
  notch (min 30, max 600 half-distance), eased over frames, lifted after 6 still frames. Only when
  the top-level state is GameState (g_in_town, from the AppCenter "Load State <..> from
  <MainState>" log) so the wheel cannot "tap" the title. A pinch counts as a tap on tutorial
  dialogs (advances them). Zoom itself not yet seen: all scratch towns are in the tutorial, which
  locks the camera. Test option: --wheel FRAME:X,Y,NOTCHES.
- Window resize: handled by the scaled picture (see Video).

## Video (gles.cpp window section; launcher Video box)
- The game always draws into an off-screen framebuffer of the picture size (--size WxH or
  "desktop" = main display in pixels); gl_swap() blits it into the window (glBlitFramebuffer,
  GL ES 3), fit with black bars, LINEAR when scaled. Scissor test is switched off around the blit
  and restored; clear colour saved/restored. So window resize and fullscreen need nothing from
  the game (OGLESResize is only called once). If the blit raises a GL error the port falls back to
  drawing straight into the window (logged "[gl] scaling the picture failed").
- --fullscreen = SDL borderless desktop fullscreen; Alt+Enter / F11 toggles. Windowed size =
  picture / display content scale, shrunk to fit the usable desktop (95% x 90%).
- Mouse: gl_window_to_game() maps screen units -> window pixels -> picture; clicks on the black
  bars are dropped, drags clamp to the edge.
- UI size: BGAndroidInfo density / screenOverride / model / screenScale do not change the menus
  (1080p tests 2026-12-21); menus are fixed pixels (Homer's dialog 736 px at 720p and 1080p). So
  "UI size" = choose a lower resolution.
- Test: TSTO_PRESENT_TEST=1 (+ WSLENV for the .exe) runs the blit in hidden runs, with a
  1600x1000 window and --tap as window positions. Verified on Windows (AMD): bars at 0,50
  1600x900, no GL errors, a window-position click on EA Login opens menu 63.
- launcher.cfg: video_mode=borderless|window, video_res=desktop|WxH (defaults borderless, desktop).

## Start-up shims (why)
- Fonts: LifecycleStart marks fonts for reload; our loading screen draws text first, so the
  game's reload routine (0x12c7a94) is called right after LifecycleStart.
- Blank screen: LifecycleOnResume (0x12c9058) sets app+0x348, which ends every frame with a
  clear to black until RebuildTextureTask clears it. That task ran before our resume, and the
  PC never loses the GL context, so the byte is cleared after LifecycleResume.
- Core package kept alive: the DLC task always unmounts and remounts core/res-core
  (0x7296a0 -> 0xd73ea4, when SimpsonsActivity.isThreadComplete is true, i.e. the asset copy is
  done). Fonts loaded before keep streaming glyphs through the destroyed archive object
  (stream +0xb0 archive, +0xb8 entry record). Android's allocator leaves that memory as it was;
  glibc hands it out again at once, the entry's "local header skipped" flag (+0x24) and data
  offset (+0x10) are reset and the fonts read zip headers -> the login/menu text crashed
  (bad read 0xa0 at 0x1426234). Fix: hook both archive destructors (0x13daddc, 0x13dae40); a
  heap archive of core/res-core destroyed after start-up is not destroyed and its object, entry
  list and file object are pinned (guest_pin: free() skips them).
- Asset tier: the master DLCIndex.xml has per-device <PropertySet> overrides. The server copies
  the full-quality one (scale="4", ipad3 menus, -100 textures) for <Device type="PC"/> while
  serving DLCIndex.zip (in memory; the DLC folder is not changed). Android audio is -wav.

## Savegame profiles (--profile FOLDER [--name NAME] [--email EMAIL])
DATA/profiles/FOLDER/ = one player: profile.txt (name=, email=; written when the profile is
created, --name/--email are ignored afterwards) and files/. With a profile, the game's files/
is split by files_path() (posix.cpp): core, audio, dlc, dexopt, DOWNLOADCACHE, appVersion,
CachedTierOverrideV2 and dlcindexcodesave stay shared in DATA/files; everything else (login
caches, tokens, prefs.txt, pc_account.txt, pc_save/) is per profile. The server takes the
display name from profile.txt (JSON-escaped); the email is stored but not sent yet (step 2:
test whether the game can start "logged in" with it). The first profile created moves the
per-user files of the pre-profile layout into itself, once. Without --profile the old layout
is used. Folder names: letters, digits, space . - _ (max 64).

## Launcher (build/linux/tsto-launcher, src/launcher/)
Plain SDL3 program (no dynarmic): savegame list, APK import, DLC download, PLAY (starts
`tsto --lib data/lib --data data --dlc DLC --out logs --profile FOLDER` with SDL_CreateProcess,
hides itself, comes back when the game exits). Portable layout next to it: tsto, fonts/
(DejaVu Sans + license, third_party/fonts), data/, dlc/ (or the folder in launcher.cfg), logs/.
- zipread.*  ZIP reader (stored/deflate). apk.*  APK/XAPK import: lib/arm64-v8a -> data/lib,
  assets/ -> data/files, base.apk copy, manifest_meta.txt from the binary manifest (AXML) +
  resources.arsc (@string values; floats printed as apktool does); output is identical to the
  apktool-made test data. Server addresses are replaced (MayhemServerURL, DLCLocation).
- dlc.*  HTTP/1.1 client (EA's DLC server is plain HTTP) + index parsing; languages all+en,
  tiers all,100,mp3,retina,ipad3,wav (same 5024 files as tools/dlc_download.py). Finished files
  are skipped, so Download also resumes.
- profiles.*  list (town name/level from land.pb: friendData(2).name(5), userData(3).level(3)),
  new (writes profile.txt + pc_account.txt), rename, copy (new account, town owner id
  rewritten), delete, import town (raw or gzip LandMessage; field 1 := the profile's
  mayhem_id; old town kept as land.before-import.pb).
- ui.*  immediate-mode widgets on SDL_Renderer, stb_truetype text (Latin-1).
- File windows: SDL_ShowOpenFileDialog / SDL_ShowOpenFolderDialog. Where none exists (WSL without
  zenity/portal) a dialog asks for the path as text; quotes are removed and, under WSL,
  "G:\x" becomes /mnt/g/x. Files dropped on the window also work (APK -> import, else town).
- apk_info.txt is removed at the start of an import and written last (marks a complete import).
- Tests without a window: --list, --new NAME [EMAIL], --copy F NAME, --import-town F FILE,
  --import-apk FILE, --dlc-status, --dlc-download, --base DIR, --dlc DIR. Window tests with
  SDL_VIDEODRIVER=offscreen SDL_RENDER_DRIVER=software: --test-frames N --test-shot X.bmp
  --test-click F:X,Y --test-type F:TEXT --test-key F:enter|esc|tab (a game it started is
  killed when the test ends).

## EA login (step 2 result, 2026-12-21)
- A preloaded EA user does NOT make the game "logged in". files/cachedTntUser is plain XML:
  TntID, TntAccessCode, TntSecret, AuthToken, AuthMethod, email, encryptedToken, nucleusId,
  migrationCheck, displayName, tokenTimestamp, checksum = CRC32(the first ten values joined +
  MayhemServerURL "http://game.tsto.local"); reader 0x716b5c, checksum 0x717f0c, CRC 0x13d1460.
  With a forged record the game opens the EA form once, drops TntAccessCode, then stays anonymous.
- The EA form (menu 63, eMenu_TNTLogInOrSignUp) takes no mouse clicks in the port (cause not
  found). So: when the game opens it (seen in the AppCenter log), main.cpp sends Android Back
  and shows a message box (skipped with --hidden). TSTO_EA_FORM=1 keeps the form for debugging.
- Keys: Esc = Android Back (BGCoreJNIBridge.keyPressed/keyReleased 4). Test option --key F:code.
- Text boxes: ScorpioJNI.showKeyboard(IIILString;String;String;II) -> type, Backspace, Ctrl+V,
  Enter hands the text to the native ScorpioJNI.setText, Esc cancels. Test option --type F:text.
  Not yet seen in use (the EA form never opened it).

## DLC
G:\GAMEPROJECT\EA\Simpsons-Tapped-Out\dlc (tools/dlc_download.py; FileSize in the index is KB).
Downloaded: English + language-neutral tiers all, 100, mp3, retina, ipad3, wav.
Missing on EA's server: DLCIndex-v4-69-5-412AA04C483EBCA5.zip (the game falls back).

## Status (2026-12-21)
- Milestone 1: all libraries load, 1527 constructors + both JNI_OnLoad run.
- Milestone 2: the loading screen renders (shot at frame 299). The game's state machine
  reaches ReachabilityTask (network check).
- Milestone 3: in-process server; Nimble C++ components start (16) and the anonymous EA login
  succeeds; Mayhem user + land token; DLC downloads with progress text on the title screen.
- GameServer-Reborn + TappedOut.proto are a protocol reference only (GPL, and its configs are EA
  data): do not copy code or values.
- Milestone 4: "Tap to play anonymously" -> LoadGameTaskList -> new town (protoland 404, PUT,
  GET) -> GameState_InGame with HUD; the intro video is skipped (displayVideo answers with
  videoVisibleCallback + videoCompleteCallback) and the tutorial dialogue shows.
  Fixed on the way: _ctype_ is a pointer in bionic (the export pointed at the table itself).
- Known problems:
  - EA "Login": the login menus read the account email through 0xd62634 (NULL when empty or
    "unset"); four callers (0x76183c, 0x76439c, 0x768a38, 0x76d1bc) pass it to strlen. Fixed:
    hooks after those calls turn NULL into "" (install_email_hooks). The login form now opens,
    but logging in needs EA's code e-mails: the server does not answer that flow (offline port).
- Saves: the game gzips the whole town it POSTs to protoland (and may gzip other bodies). The
  server unpacks gzip bodies before storing (gunzip_if_needed) and also on GET, for saves stored
  packed before this fix. Sending the packed bytes back made the game spin in LoadGameTaskList.
- Next: OpenAL check in town, AndroidBitmap, ITracking no-ops,
  Windows build, launcher (APK import + DLC download option).

## Quit, sound, DLC cache (2026-12-21)
- Quit: the game's "Quit game" calls static SimpsonsActivity.pressBackButton (Android:
  moveTaskToBack). It sets g_quit_requested; the main loop (also on window close) hides the
  window, calls LifecyclePause, LifecycleStop, BGCoreJNIBridge.pause and
  LifecycleApplicationPause (what processPaused does on Android, so the game saves to
  files/save/), keeps pumping until the server has been idle 1 s (server_idle_for), at most
  10 s, then exits. Test switch: --quit FRAME.
- Sound: the game reads play_music/slider_music and play_sfx/slider_sfx in ScorpioJNI.init
  (missing = muted, volume 0). Android writes them on first run with the manifest's
  SliderMusic (0.5) / SliderSFX (1.0) through ScorpioJavaUtils.setAppDefaultLevels; the
  in-game Options call that too. jni_audio_defaults() writes them when missing; the JNI
  method is implemented. Found by: every alSourcef(AL_GAIN) was 0; the sound groups'
  volume (+0x44) came from the sound manager's +0x4c/+0x50. "[al] 10 s: ..." lines (first
  minute) show plays and output peak.
- DLC cache: the game wants every package of the current index unpacked in
  files/dlc/<dir>/<package>/ (entries 0, 1, ...; it checks "<package>/0") and otherwise shows
  "Downloading x/3029 MB" forever (EnableBGDownloadAndroid=0 and the Android background
  downloader is not there). dlc_cache.cpp (called from host_path for /tsto/files/dlc/...)
  unpacks a missing entry from <DLC folder>/<dir>/<package>.zip on first open. Startup
  unpacks the 1033 "0" files (~76 MB); a town load about 2.5 GB more, once. Uses the
  launcher's zipread.cpp/fsutil.cpp (both now built into tsto too).
- Open: on Linux, a scratch copy of the user's Windows-made town (RKM) stops before the
  game sends protoClientConfig (no request, sometimes "Cannot connect" later). The same copy
  works on Windows; the Linux test town TapA works. Not prefbackup/LoadingFunnelLog/
  CachedRecentCategories.

## Videos (2026-12-21)
- displayVideo(path, flags) -> video.cpp: decoder thread (video_mf.cpp: Media Foundation source
  reader, RGB32 + float audio; Linux: none yet, skipped as before), frames drawn over the game's
  picture by gl_draw_video (texture + blit, letterboxed, flipped) before gl_swap; sound in its
  own SDL audio stream, started with the first frame. videoVisibleCallback on the first
  video_frame, videoCompleteCallback(true) at the end / skip. Click or Esc skip only if flags&1
  (canSkipVideo; intro = flags 2, not skippable, as on Android). isPlayingVideo and
  stopVideoIfPlaying implemented. --tap / --key 4 during a video go to the video.
- Movies come from unzip="true" packages (only movie-*: intro, cutscene01-03, Superheroes
  QuestFailed, MaggieIntro/Outro): entry "1" is itself a zip; the game expects
  files/dlc/<name>.mp4. dlc_cache.cpp fill_movie() unpacks it from the package of the size the
  game uses (the one whose "0" it already has).
- Verified on Windows: intro 40.8 s, 1223 frames, ends and the tutorial starts. Not yet: the
  movie viewer, Linux (plan: ffmpeg/ffprobe as a child process if installed).

## Content order (found 2026-12-21, not done)
- All quests of every update are in one package (gamescripts-r497432, 4003 xml). Live events
  were limited by dates (<Name>_gameconfig.xml Dates, quests' <Requirement type="time"
  start/end>); permanent quests only by other requirements: 186 quest files depend on the early
  tutorial quest "MyPad", e.g. the 2013 season-24 finale event SeasonFinale24 "YardSale" (no time limit) --
  which is why it starts during the tutorial.
- The game's clock is ours: posix.cpp now_ns_real() and the server's lobby/time.

## Donuts for money (2026-12-21)
Launcher "Donuts" button (profiles.cpp profile_exchange): lowers LandMessage.userData.money
(3.5) in land.pb, adds the donuts as "purchased" in currency.pb, keeps
land/currency.before-exchange.pb, removes land_token.txt. Price 100 x level (user's choice).
Test switch: tsto-launcher --exchange FOLDER N. Verified on a copy of RKM: the game loaded and
re-saved the lowered money. Field names come from LandData.proto embedded in libscorpio.

## Content calendar (2026-12-21)
User decision: updates unlock in release order; per town date; jumps when the story that is
out is finished; new towns only.
- calendar.cpp: per-town offset (files/pc_calendar.txt town_ms/real_ms; "off" line disables).
  New town = no pc_save/land.pb at start -> starts 2012-03-01 08:00. Old towns: off.
  Offset applied in posix now_ns_real (time/gettimeofday/clock_gettime realtime),
  server now_ms (lobby/time, currency), pthread cond_timedwait deadline (+offset).
- calendar_data.cpp: timeline from the DLC folder's 125 gamescripts-r*.zip (4.13 r180893 ..
  4.69 r497432), cached data/files/calendar_timeline.txt (local, EA-derived: never ship).
  quest first rev; rev date = earliest new *_Start >= previous rev date (monotonic);
  points = all named dates (+rev dates), 2012-03-01..2025-01-25 (1581); story = quests with
  icon, not repeatable, not dailyTask (7689).
- Patch: the newest gamescripts package in files/dlc (shared) when a calendar town runs:
  every quest first seen after r180893 gets <Requirement type="time" start="<rev date>"
  triggerEvent="true"/> (literal dates work: monorail_config uses them). reqType="any"
  quests skipped (12). Inner zip rewritten (deflate); entry "0" (BGrm map: name\0 then u32 BE
  unpacked size) sizes fixed. Patched list in data/files/calendar_patched.txt -- NOT in
  files/dlc/<dir>/: the game takes every name there for a package (tried "<pkg>.calendar-v1").
  Undo: delete the package folder + its line.
- Moving on: server protoland POST -> calendar_land_saved(active quests: questData 11
  {questID 2, questState 3; 3 = in progress, 5 = done}, userData 23 tutorialComplete).
  No story quest in progress on two saves >= 2 min apart -> calendar_advance(next point).
  Never during the tutorial. Test: TSTO_CALENDAR_TEST=1 (10 s, no tutorial check),
  =jump (also ignores story quests).
- Verified (Linux + Windows): 2012 town starts only base quests (no TSTOTE / KillGil);
  a town at 2016-02-24 gets 4.14-4.19 quests, not later; a date moved forward on an existing
  town releases its quests on the next start; a live jump during play is fine.
- Cause of the user's tutorial interruption: real clock 2026 > TSTOTE_End, so the farewell's
  after-end quests (Denouement_5, TSTOTE_MasterQuest) fired. SeasonFinale24 (YardSale) is
  the 2013 season-24 finale, not the game's last event (earlier note was wrong).
- Shop items (v2, 2026-12-22): <Building>/<Character>/<Consumable> definitions (with id) first
  seen after r180893 get the date in their direct-child VisibilityRequirements (shown in the
  shop) and Requirements (buy); level rules stay (e.g. Spiffanys: date + level 50/53). Shop
  menus (storemenu*.xml) only list items. Depth-aware insert (gate_element): nested Job/Skin
  lists untouched. Patch always from the DLC zip originals (calendar_src0/1.tmp), so a v1
  package is redone. 20068 quests+items, 15060 later, 15248 gated in 874 files; Python XML
  check: none of the changed files became malformed. Timeline v2 / mark calendar-v2.

## Linux videos (2026-12-22)
video_ffmpeg.cpp: ffmpeg child (next to the exe first, then PATH), started with posix_spawn
(not fork: the JIT maps lots of memory). "ffmpeg -i FILE" stderr gives WxH / fps / audio;
then one ffmpeg: -map 0:v:0 rawvideo rgba pipe:1, -map 0:a:0 f32le 2ch 48 kHz pipe:3; one
thread poll()s both pipes. t = frame/fps. Stop: close pipes + SIGTERM. No ffmpeg: video
skipped with a log line. Tested with Ubuntu's ffmpeg 6.1.1 (intro 1280x720 29.97 fps).
- Pre-4.13 content (2026-12-22, timeline v3): user saw Thanksgiving 2014 "Leftovers" (needs
  only MyPad) right after the tutorial. Old update folders (3_0_0 .. 4_13_*, 92) give the
  order (version key, then known date); OLD_DATES = estimated holiday-event start dates
  (my estimates, wiki fetch got HTTP 402); others interpolated between neighbours. A base
  quest/item's file stem (thanksgiving2014_quests.xml -> thanksgiving2014) matched to a
  folder label (exact; or label prefix of stem / stem prefix of label, len >= 5, not before a
  year) gets that date: 3194 elements. General files (quests_general/social/
  buildingunlocks/dynamic/tutorial) stay ungated. Later versions' dates start after the
  newest old date. Corrections: data/release_dates.txt "<label> YYYY-MM-DD"; its crc is in the
  timeline ("fixes"), a change or removal rebuilds. Patch mark = calendar-v3-<timeline crc>.
- Wiki dates (2026-12-23, timeline v6): OLD_DATES = release dates from simpsonswiki.com "The
  Simpsons: Tapped Out content updates and gameplays" (Fandom wiki refuses fetches: HTTP 402).
  Level updates matched by the level their files require (artieziff_*.xml mostly level 45 ->
  Level 45, 2014-09-17). Later versions bunched: 4.14 - 4.17 scripts all dated 2015-05-26 (next
  2015-11-30), so mid-2015 content came at once. Now LATER_DATES (4.14 - 4.29, to 2017-11): a
  later quest/item whose first file matches a dated update label (same matching as before) of
  version within +-1 of its script version's folder gets that date (also a calendar point);
  others keep the version date. LATER_ALIASES: file names unlike their folder (july4th2015 ->
  4thofJuly2015, muscularmarge, halloween2015, declandesmond, ginavendetti). June2015 and
  SoccerCup2015 = Tap Ball. Undated (no wiki match): CaptainMurdoch, Maggie, WiseGuy, CRUE,
  FilmSetPromo, BFCM2017.
  From 2018 on the version dates look regular (a version every few weeks at event starts); not
  checked against the wiki yet.
- Events hold back other updates (user 2026-12-23; timeline v9): hold_back_for_events. Event =
  file stem with a date file whose act-like names (Act/Chapter/Part/Week/Start; not End/Kill/
  Takedown/Reminder/Last/Expire/Stop/Close/Prize; "weekend" counts as week) fall after its items'
  earliest gate, within -1..+75 days (files keep stale years). Non-event content gated in
  (start, last act] -> last act + 1 min (new point). Other events never moved (past their own
  end their quests are lost). 85 events, 988 items held. TSTO_CALENDAR_EVENTS=1 logs the list.
- Retired event dates (found 2026-12-23): EA moved 521 dates of 34 events (2015 - 2017) back
  exactly one year in later versions (Terwilligers_ActOne_Start 2015-01-01 -> 2014-01-01), so a
  calendar town on the newest scripts would find them over. Timeline "undate <file> <name> <ms>"
  (first value, when newest = first - 365/366 days); calendar_patch_scripts writes them back in
  date files (undate_file). 516 restored in r497432 (one file gone). Not play-tested in an event.
- Level rule + one update at a time (user 2026-12-23, timeline v13). Timeline "slevel <ms> <L>":
  story quests' direct <Requirements> level (direct_level; conditionals ignored), L 2..60
  (LEVEL_MAX; Raphael milestones go to 939), from their gate, or for ungated general-file
  quests from LEVEL_DATES[L] (wiki "Level N", L >= 21). calendar_land_saved gets userData(3)
  .level(3); calendar_level_needed > 0 -> no jump ("waiting for level N" in the log).
  one_update_at_a_time: story-owning non-generic stems sharing a gate date: events together
  first, the others +1, +2 ... min (then hold_back pushes those inside an event past it).
  Deadlock guard: anything a story quest refers to (attribute values matched to
  Building/Character/Consumable/Quest keys) never comes later than that quest (8 cases).
  dates.xml (pre-2015 shared dates, "THOHTwentyFourteen..." -> thoh2014) now read too; 90
  events. 2013 events: data too mixed (XMAS 2013 filed as "XMASTwentyFourteen"), mostly missed.

## Event loading screens
- The game builds its loading screen from core/core-splashes-<size>/1 (zip of EA ".rgb": 4 zero
  bytes, u16 LE w, u16 LE h, RGBA; `<name>.txt` = used part). On 16:9 it shows exactly the centred
  2869x1614 of the 3945x1614 background (checked with a grid picture).
- src/loading_screen.cpp: host_path sends core/core-splashes-*/1 to a copy whose splashscreen.rgb is
  the picture picked from data/loading_screens/list.txt by the town's date (events > regular), with
  lang_*/splashfamily/splashmattsig cleared (the pictures have them drawn in). Same entry sizes, so
  the package map "0" stays valid. Cache: data/files/loading_screen_cache/. Calendar towns only.
- tools/loading_screens.py prepares a player's own pictures (donut spinner inpainted at its fixed
  spot ~91%/89%, 16:9 fit, blurred sides). The pictures never ship.

## Windows/Linux line ends (2026-12-23)
- The calendar never worked on Windows after the timeline cache came: build_timeline wrote it in
  text mode (CRLF), load_timeline read it raw and the header "tsto-calendar-timeline N\r" did not
  match -> "no timeline: content is not held back", every quest out (user saw Thanksgiving 2014
  "Leftovers" at level 5). Now written binary; the loader strips CR.
- Same class: prefs.txt (Windows text mode) read on Linux kept CR in values; pc_device_id with CR
  made the client-config URL invalid (curl code 3) -> "Cannot Connect to Server". That was the
  old "Linux-only stall with a copy of a Windows-made town". prefs now binary + CR stripped;
  pc_account.txt, pc_calendar.txt, manifest_meta.txt readers strip CR.

## Wheel zoom drift (2026-12-23, fixed)
- User: wheel zoom scrolls left/right by wheel direction. Measured (TESTTOWN copy, ORB +
  similarity fit, scratch sim_meas.py): the game zooms about a FIXED screen point (w/2 + 167, h/2)
  at 1024x768, 1280x720 and 1920x1080, whatever the pinch midpoint; most likely the middle of the
  area beside the fixed-size quest column (game design, phones too). Zoom = r^0.64 of the finger
  distance ratio; the game pans kPan = 0.705 px per px of midpoint movement.
- Fix (WheelPinch): the midpoint moves (1 - r^0.64) * (pointer - pivot) / kPan, pivot fitted with
  the pan at (w/2 + 131, h/2): zoom now holds the spot under the pointer: pointer (300,200) ->
  fixed point (306,201), (1000,500) -> (1001,495), centre -> (656,360); 3 notches in past the
  max zoom (400,250) -> (398,240); 3 out from max -> (446,276). 3 in/out cycles: view back within
  ~15 px. Moves in <= 2 px steps alternating the finger order. TSTO_WHEEL_PIVOT=off / =X (tests).

## Stress test: a huge town (2026-12-23)
- Test-only switches: TSTO_PERF=1 logs "[perf]" every 60 frames (average/slowest frame, the time
  inside the game's own frame call, memory) and any frame over 0.5 s. TSTO_PROF=1 samples the
  main thread's guest PC/LR ~200 times a second and logs the top ones every 10 s ("[prof]").
  (With TSTO_PROF a plain SIGTERM did not end the process; use kill -9 in tests.)
- Town made by a scratch script: level 999 (the game caps it at 939), all 210 buyable land
  blocks, 1811 buildings/decorations (smallest first, packed by footprint), 1021 characters.
  Footprints come from <asset>.xml beside each sprite in the packages (<Building x= z=>).
  Everything together needs ~146,000 tiles; the land has ~54,000, so "one of everything" can't fit.
- Overlapping buildings make the game's drawing-order sort (Land::triggerBuildingSort, insert at
  libscorpio-neon 0x112e364) run for many minutes; with no overlaps the first load sorts for
  ~25 s, and later loads take ~3 s (the order is kept in the save).
- Results (Linux, 1280x720, no frame cap): plain test town 4.7 ms/frame; huge town 10-14 ms
  (70-100 fps), of which 8-12 ms is the game's own code in the JIT and ~2.5 ms the port.
  Memory 1.3 GB. ~800 "character unlocked" popups the first time.
- More cores would not help much: the slow part is EA's single-threaded town code.

## PC options panel, interface size, zoom-out limit (2026-12-23)
- src/overlay.cpp: own GL ES 2 drawing (rects + DejaVu text via stb_truetype) into the game's
  picture before it is shown; saves/restores all GL state it touches. src/pc_options.cpp: the
  panel (F10 / three-bar button top right in town), settings in <data>/pc_options.txt.
- The game reads its screen size once: OGLESResize mid-game half-works (HUD moves, town drawn in
  pieces; OGLESInit after it does not help). So the interface size = a bigger picture chosen at
  start (picture = asked size / UI size, capped at 8192), scaled into a window of the asked size.
  Menus have a fixed size in pixels, and so does the zoom limit: a bigger picture shows more town.
- Zoom limit: the town's range object (from 0xd66e90; min/max floats at +0xa8/+0xac, 0.4..1.2
  in Springfield; 0.6..1.4 constants at 0x3fae14 when none) is read at 0x109702c, 0x1096eb0,
  0xe37bd4 and 0x1050b9c; hooks set min = original min * factor. The camera copies the range at
  load (0x1050ba4 stores it to camera+0x44, zoom at +0x84) and later changes its copy (seen
  0.5..0.5), so a new factor applies after a restart. Live rescaling was tried and dropped.
- "Restart now": the game saves, exits with code 3, the launcher starts it again (same profile);
  pc_options.txt "restart_fullscreen" keeps the display mode once.
- Minimized: no presenting, 40 ms sleep per frame (the game keeps running).
- Test key: --key FRAME:9999 toggles the panel; --tap goes through the panel first.

## Release 0.1.0 (2026-12-25)
- `tools/package_release.sh`: runs build.sh + build_win.sh, stages in ~/tsto-build/release-stage
  (G: ignores Unix permissions), makes release/TappedOut-PC-v<VERSION>-windows-x64.zip and
  -linux-x64.tar.gz (version = VERSION in build_win.sh, also shown in dist/README.txt's title),
  refuses EA/player files. Linux programs link libstdc++/libgcc/libatomic statically; only glibc
  and the bundled libSDL3.so.0 remain.
- Port licence: MIT (user's choice), LICENSE, copied as licenses/tapped-out-pc-port.txt.
- `../make_github_folders.sh` -> ../github/tapped-out-pc (89 files: src, tools, dist, scripts,
  notes, zlib sources, stb_truetype, DejaVu; no dynarmic/SDL3, README.md says how to fetch them).
  A copy of that folder built (with dynarmic + SDL3 linked in).
- Checked: both packages unpacked fresh reach the title screen (Windows exe on Windows, Linux
  binary), launcher --list; Defender scan of the unpacked Windows zip: no threats.

## Name change (2026-12-28, user's choice)
The release is Snopsmis-Taplet-Tapfest. Programs: Snopsmis-Taplet-Tapfest(.exe) = the game (was
tsto), Snopsmis-Launcher(.exe) = the launcher (was tsto-launcher). Window titles, the launcher
heading, the exe version info and the README say Snopsmis-Taplet-Tapfest; texts that say what it
plays ("your Tapped Out APK") stay. The build scripts delete the old-named outputs in build/.
Internal names unchanged: ~/tsto-build, tsto-debug.exe (crash reports), logs/tsto.log, /tsto/ paths.
package_release.sh writes Snopsmis-Taplet-Tapfest-v<ver>-*.zip/.tar.gz to
G:\GAMERELEASES\TAPPED-OUT\SNOPSMIS-TAPLET-TAPFEST\releases; make_github_folders.sh fills that
folder itself (keeps .git and releases/).

## One real day between updates, unmatched event files (2026-12-29, user's request)
- User's TESTTOWN (2012-03, level 6) had Super Bowl 2014, Married to the Blob, DoFF and Season
  Premiere 2013 stories running right after the tutorial: their files (superbowl_quests.xml,
  doff_..., marriedtotheblob_..., seasonpremiere2013_..., also quests_thoh, quests_valentines,
  moesnewsuit, seasonfinale24, promoqueenhelvetica) are in the first script version and match no
  update folder name, so they were "there from the start". calendar_data.cpp FILE_DATES gives
  them dates (exact file stem only; release_dates.txt can override). Timeline v14; +135 gated.
  promomansionofsolidgold needs the building first, so it is left alone.
- calendar.cpp REST_MS: a jump needs 24 real hours since the last jump (or the town's start;
  real_ms in pc_calendar.txt). Log: "story finished; the next update comes in N hours".
  Test switch TSTO_CALENDAR_TEST=rest: ignores story quests and level, keeps the real day.

## Skip the tutorial (started 2026-12-29, user's request)
Goal: launcher option "skip the tutorial" = the town exactly as after the tutorial, plus the
rewards of cleaning all debris on the land that is open (CleanupSpringfield: 35 cash, 1 XP,
2% donut each; ~500 debris in a new town, only those on owned land count; debris on land
not yet bought stays). Step 1 DONE: server.cpp records every save during the tutorial
(pc_save/tutorial/step-NNN.pb) and the first after it (done.pb + done-currency.pb); towns
already past the tutorial record nothing. Next: the user plays the tutorial once; from
done.pb a recipe (buildings/positions, quest states, characters, level) goes into the port's
code, so nothing of EA's is shipped; the launcher writes it into a new town.
- 2026-12-29 DONE (Linux-tested): recipe from the user's recorded TUTORIAL town (data/profiles/
  TUTORIAL, kept in the play folder) -> tools/make_tutorial_recipe.py TUTDIR SCHEMA OUT ->
  src/tutorial_recipe.inc (local only: make_github_folders.sh removes it; without it there
  is no skip). SCHEMA = LandData.proto as text (scratchpad landdata_schema.txt, made from
  the descriptor in libscorpio at "\n\x0eLandData.proto"). New towns are the same but object
  ids are shifted (counter start differs: +1002/+1003 seen); tutorial_skip.cpp matches by
  the lowest building id (k) and gives tutorial-made objects ids above the counter (k2).
  Bonus: debris on open land after the tutorial = 2 pieces (+70 cash, +2 XP); land blocks:
  16 tiles, 64x64, block (row,col) = ((y+110)/16, (x+48)/16) fitted on three towns.
  Flow: launcher writes files/pc_skip_tutorial.txt; first full save -> server rewrites
  land.pb + currency (95 donuts), ignores later saves, pc_request_restart (exit 3); next
  start tutorial_skip_startup deletes the game's own copy files/save/<id>{,B,Extra,ExtraB}
  (else the game loads its copy and saves it over ours). Verified: reloaded town level 5,
  Ned unlocks, Kwik-E-Mart/houses in place. Not yet run on Windows or via the launcher.
