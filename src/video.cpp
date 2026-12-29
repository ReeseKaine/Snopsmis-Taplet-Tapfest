// video.cpp -- playing the game's videos over its picture (see video.h).
//
// As on Android: the game keeps running underneath, ScorpioJNI.videoVisibleCallback goes out
// when the video shows and videoCompleteCallback(true) when it ends or is skipped. A click or
// Esc skips only when the game says so (flags & 1, canSkipVideo); clicks never reach the game
// while a video plays. The picture clock starts with the first frame; the sound goes to an SDL
// audio stream of its own, started at the same moment.
#include "video.h"
#include "gles.h"
#include "jni.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

void glog(const char *fmt, ...);

namespace {

struct Frame {
    int w = 0, h = 0;
    double t = 0;
    std::vector<u8> rgba;
};

struct Player : VideoSink {
    std::mutex m;
    std::condition_variable cv;
    std::deque<Frame> q;
    bool done = false;              // the decoder has finished (or failed)
    std::string err;
    std::atomic<bool> stop{false};
    SDL_AudioStream *as = nullptr;
    int as_rate = 0, as_ch = 0;
    size_t frames_in = 0;

    bool frame(int w, int h, double t, std::vector<u8> &&rgba) override {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [&] { return q.size() < 6 || stop.load(); });
        if (stop) return false;
        q.push_back(Frame{w, h, t, std::move(rgba)});
        frames_in++;
        return true;
    }
    void audio(int rate, int channels, const float *pcm, size_t n) override {
        std::lock_guard<std::mutex> lk(m);
        if (stop || n == 0) return;
        if (!as || rate != as_rate || channels != as_ch) {
            if (as) SDL_DestroyAudioStream(as);
            SDL_AudioSpec spec{SDL_AUDIO_F32, channels, rate};
            as = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);   // starts paused
            as_rate = rate;
            as_ch = channels;
            if (!as) glog("[video] no sound: %s\n", SDL_GetError());
        }
        if (as) SDL_PutAudioStreamData(as, pcm, (int)(n * channels * sizeof(float)));
    }
    bool stopping() override { return stop; }
};

Player *g_p;
std::thread g_th;
int g_flags;
bool g_visible_sent;
Uint64 g_t0;            // ns: when t = 0 is on screen (0: not started)
Frame g_cur;
std::string g_name;

void end(bool tell_game, const char *why) {
    if (!g_p) return;
    g_p->stop = true;
    g_p->cv.notify_all();
    if (g_th.joinable()) g_th.join();
    if (g_p->as) SDL_DestroyAudioStream(g_p->as);
    glog("[video] %s: %s (%zu frames)\n", g_name.c_str(), why, g_p->frames_in);
    delete g_p;
    g_p = nullptr;
    g_cur = Frame();
    if (tell_game) {
        if (!g_visible_sent) jni_call_native("com/ea/simpsons/ScorpioJNI", "videoVisibleCallback", {});
        jni_call_native("com/ea/simpsons/ScorpioJNI", "videoCompleteCallback", {1});
    }
}

}  // namespace

bool video_play(const std::string &path, int flags) {
    if (g_p) end(false, "replaced by the next video");
    SDL_InitSubSystem(SDL_INIT_AUDIO);
    g_p = new Player;
    g_flags = flags;
    g_visible_sent = false;
    g_t0 = 0;
    g_name = path.substr(path.find_last_of("/\\") + 1);
    Player *p = g_p;
    g_th = std::thread([p, path] {
        std::string err;
        bool ok = video_decode(path, *p, err);
        std::lock_guard<std::mutex> lk(p->m);
        p->done = true;
        if (!ok) p->err = err.empty() ? "cannot play it" : err;
    });
    glog("[video] playing %s (flags %d: %s)\n", path.c_str(), flags, flags & 1 ? "a click skips it" : "cannot be skipped");
    return true;
}

bool video_active() { return g_p != nullptr; }

void video_frame() {
    if (!g_p) return;
    if (!g_visible_sent) {   // Android: when the video surface is up
        g_visible_sent = true;
        jni_call_native("com/ea/simpsons/ScorpioJNI", "videoVisibleCallback", {});
        if (!g_p) return;
    }
    bool finished = false;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(g_p->m);
        Uint64 now = SDL_GetTicksNS();
        while (!g_p->q.empty()) {
            Frame &f = g_p->q.front();
            if (!g_t0) g_t0 = now - (Uint64)(f.t * 1e9);
            if ((double)(now - g_t0) / 1e9 < f.t) break;
            g_cur = std::move(f);
            g_p->q.pop_front();
        }
        // the sound starts with the picture (its stream can come a little after the first frame)
        if (g_t0 && g_p->as && SDL_AudioStreamDevicePaused(g_p->as)) SDL_ResumeAudioStreamDevice(g_p->as);
        g_p->cv.notify_all();
        if (g_p->done && g_p->q.empty()) {
            err = g_p->err;
            // the picture is done; let the sound run out (at most 2 s after the last picture)
            bool late = g_t0 && (double)(now - g_t0) / 1e9 > g_cur.t + 2.0;
            finished = !err.empty() || !g_p->as || SDL_GetAudioStreamQueued(g_p->as) == 0 || late;
        }
    }
    gl_draw_video(g_cur.rgba.empty() ? nullptr : g_cur.rgba.data(), g_cur.w, g_cur.h);
    if (finished) end(true, err.empty() ? "finished" : err.c_str());
}

void video_tap() {
    if (g_p && (g_flags & 1)) end(true, "skipped");
}
void video_back() { video_tap(); }
void video_tap_force() {
    if (g_p) end(true, "stopped by the game");
}
void video_stop() {
    if (g_p) end(false, "stopped (quitting)");
}
