// video_ffmpeg.cpp -- the video decoder on Linux: the system's ffmpeg program (or one placed next to
// tsto), run as a child process. It writes the pictures as raw RGBA to one pipe (its stdout) and the
// sound as 48 kHz stereo float to another (fd 3); one thread reads both with poll(), so neither pipe
// can fill up and stall ffmpeg. Without ffmpeg the game's videos are skipped, as before.
#ifndef _WIN32
#include "video.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char **environ;
static const int AUDIO_RATE = 48000, AUDIO_CH = 2;

// ffmpeg next to the program first (a player can drop a static build there), then the PATH
static std::string find_ffmpeg() {
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = 0;
        std::string dir(exe);
        dir = dir.substr(0, dir.rfind('/'));
        std::string p = dir + "/ffmpeg";
        if (access(p.c_str(), X_OK) == 0) return p;
    }
    const char *path = getenv("PATH");
    std::string ps = path ? path : "/usr/local/bin:/usr/bin:/bin";
    size_t b = 0;
    while (b <= ps.size()) {
        size_t e = ps.find(':', b);
        if (e == std::string::npos) e = ps.size();
        std::string p = ps.substr(b, e - b) + "/ffmpeg";
        struct stat st;
        if (e > b && stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(p.c_str(), X_OK) == 0) return p;
        b = e + 1;
    }
    return "";
}

// runs ffmpeg with the given arguments; out_fds[i] gets the read end of the child's fd child_fds[i]
static pid_t spawn(const std::string &prog, const std::vector<std::string> &args, const std::vector<int> &child_fds, std::vector<int> &out_fds) {
    std::vector<int> wr;
    out_fds.clear();
    for (size_t i = 0; i < child_fds.size(); i++) {
        int p[2];
        if (pipe2(p, O_CLOEXEC) != 0) return -1;
        out_fds.push_back(p[0]);
        wr.push_back(p[1]);
    }
    std::vector<char *> argv;
    argv.push_back((char *)prog.c_str());
    for (auto &a : args) argv.push_back((char *)a.c_str());
    argv.push_back(nullptr);
    // posix_spawn, not fork: the game process maps a lot of memory (the ARM code's JIT)
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    bool has2 = false;
    for (size_t i = 0; i < wr.size(); i++) { posix_spawn_file_actions_adddup2(&fa, wr[i], child_fds[i]); has2 |= child_fds[i] == 2; }
    if (!has2) posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid = -1;
    if (posix_spawn(&pid, prog.c_str(), &fa, nullptr, argv.data(), environ) != 0) pid = -1;
    posix_spawn_file_actions_destroy(&fa);
    for (int w : wr) close(w);
    if (pid < 0) { for (int r : out_fds) close(r); out_fds.clear(); }
    return pid;
}

// size, frame rate and whether there is sound, from "ffmpeg -i FILE" (it prints the streams on
// stderr and stops: no output file given)
static bool probe(const std::string &ff, const std::string &path, int &w, int &h, double &fps, bool &audio, std::string &err) {
    std::vector<int> fds;
    pid_t pid = spawn(ff, {"-hide_banner", "-nostdin", "-i", path}, {2}, fds);
    if (pid < 0) { err = "could not start ffmpeg"; return false; }
    std::string text;
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0) text.append(buf, (size_t)n);
    close(fds[0]);
    int st;
    waitpid(pid, &st, 0);
    w = h = 0; fps = 0; audio = false;
    size_t p = 0;
    while ((p = text.find("Stream #", p)) != std::string::npos) {
        size_t e = text.find('\n', p);
        std::string line = text.substr(p, e == std::string::npos ? std::string::npos : e - p);
        p += 8;
        if (line.find(": Audio:") != std::string::npos) audio = true;
        if (line.find(": Video:") == std::string::npos || w) continue;
        // "..., yuv420p(tv, bt709), 1280x720 [SAR 1:1 DAR 16:9], ..., 30 fps, ..."
        for (size_t i = 0; i + 3 < line.size(); i++) {
            if (!isdigit((unsigned char)line[i]) || (i && isalnum((unsigned char)line[i - 1]))) continue;
            int a, b, used = 0;
            if (sscanf(line.c_str() + i, "%dx%d%n", &a, &b, &used) == 2 && used > 2 && a > 0 && b > 0) { w = a; h = b; break; }
        }
        size_t f = line.find(" fps");
        if (f != std::string::npos) {
            size_t s = line.rfind(' ', f - 1);
            fps = atof(line.c_str() + s + 1);
        }
        if (fps <= 0) {
            f = line.find(" tbr");
            if (f != std::string::npos) fps = atof(line.c_str() + line.rfind(' ', f - 1) + 1);
        }
    }
    if (!w || !h) { err = text.find("No such file") != std::string::npos ? "file not found" : "ffmpeg found no video in the file"; return false; }
    if (fps <= 0 || fps > 240) fps = 30;
    return true;
}

bool video_decode(const std::string &path, VideoSink &sink, std::string &err) {
    std::string ff = find_ffmpeg();
    if (ff.empty()) { err = "no ffmpeg on this system (install the ffmpeg package to see the videos)"; return false; }
    int w, h;
    double fps;
    bool has_audio;
    if (!probe(ff, path, w, h, fps, has_audio, err)) return false;
    glog("[video] ffmpeg: %dx%d, %.3f fps, %s\n", w, h, fps, has_audio ? "with sound" : "no sound");

    std::vector<std::string> args = {"-hide_banner", "-nostdin", "-v", "error", "-i", path,
                                     "-map", "0:v:0", "-f", "rawvideo", "-pix_fmt", "rgba", "pipe:1"};
    if (has_audio) {
        std::vector<std::string> a = {"-map", "0:a:0", "-f", "f32le", "-ac", std::to_string(AUDIO_CH), "-ar", std::to_string(AUDIO_RATE), "pipe:3"};
        args.insert(args.end(), a.begin(), a.end());
    }
    std::vector<int> fds;
    pid_t pid = spawn(ff, args, has_audio ? std::vector<int>{1, 3} : std::vector<int>{1}, fds);
    if (pid < 0) { err = "could not start ffmpeg"; return false; }

    const size_t frame_bytes = (size_t)w * h * 4;
    std::vector<u8> pic(frame_bytes);
    size_t have = 0;
    long frames = 0;
    std::vector<char> abuf(1 << 16);
    size_t apart = 0;   // bytes of an unfinished sample frame carried over
    const size_t asize = sizeof(float) * AUDIO_CH;
    bool vopen = true, aopen = has_audio, stopped = false;
    while ((vopen || aopen) && !stopped) {
        if (sink.stopping()) { stopped = true; break; }
        pollfd pf[2];
        int n = 0, vi = -1, ai = -1;
        if (vopen) { pf[n] = {fds[0], POLLIN, 0}; vi = n++; }
        if (aopen) { pf[n] = {fds[1], POLLIN, 0}; ai = n++; }
        int r = poll(pf, (nfds_t)n, 200);
        if (r < 0 && errno != EINTR) break;
        if (r <= 0) continue;
        if (vi >= 0 && pf[vi].revents) {
            ssize_t got = read(fds[0], pic.data() + have, frame_bytes - have);
            if (got <= 0) vopen = false;
            else if ((have += (size_t)got) == frame_bytes) {
                std::vector<u8> out(frame_bytes);
                out.swap(pic);
                have = 0;
                if (!sink.frame(w, h, (double)frames++ / fps, std::move(out))) { stopped = true; break; }
                pic.resize(frame_bytes);
            }
        }
        if (ai >= 0 && pf[ai].revents) {
            ssize_t got = read(fds[1], abuf.data() + apart, abuf.size() - apart);
            if (got <= 0) aopen = false;
            else {
                size_t total = apart + (size_t)got, whole = total / asize;
                if (whole) sink.audio(AUDIO_RATE, AUDIO_CH, (const float *)abuf.data(), whole);
                apart = total - whole * asize;
                if (apart) memmove(abuf.data(), abuf.data() + whole * asize, apart);
            }
        }
    }
    for (int fd : fds) close(fd);
    if (stopped) kill(pid, SIGTERM);
    int st = 0;
    waitpid(pid, &st, 0);
    if (!stopped && frames == 0) { err = "ffmpeg could not decode the video"; return false; }
    glog("[video] ffmpeg: %ld frames%s\n", frames, stopped ? " (stopped)" : "");
    return true;
}
#endif
