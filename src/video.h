// video.h -- the game's videos (ScorpioJavaUtils.displayVideo: the intro, cutscenes, the movie
// viewer). On Android a MediaPlayer on top of the game; here a decoder thread (video_mf.cpp on
// Windows, video_ffmpeg.cpp on Linux) and the frames drawn over the game's picture.
#pragma once
#include "host.h"

#include <string>
#include <vector>

// main thread
bool video_play(const std::string &host_path, int flags);   // false: cannot play (skip it)
bool video_active();
void video_frame();     // every frame, after the game drew and before gl_swap
void video_tap();       // a click: skips the video if the game allows it (flags & 1)
void video_back();      // Esc: the same (Android's Back)
void video_tap_force(); // the game's stopVideoIfPlaying: ends it and tells the game
void video_stop();      // quitting: stop without telling the game

// decoder backends (run on the decoder thread)
struct VideoSink {
    virtual ~VideoSink() {}
    // a picture: RGBA, top row first, shown at t seconds; blocks while enough are waiting.
    // false: stop decoding
    virtual bool frame(int w, int h, double t, std::vector<u8> &&rgba) = 0;
    virtual void audio(int rate, int channels, const float *pcm, size_t frames) = 0;   // interleaved
    virtual bool stopping() = 0;
};
bool video_decode(const std::string &path, VideoSink &sink, std::string &err);   // until the end
