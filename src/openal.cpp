// openal.cpp -- the part of OpenAL the game uses (32 functions), as a small mixer on SDL3 audio.
// Sources play static buffers or queues of buffers (music streaming); mono sources get distance
// attenuation and left/right panning from their position, stereo ones play as they are (as in
// OpenAL). One lock covers the API and the mixing callback.
#include "host.h"


#include <SDL3/SDL.h>

#include <cmath>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

namespace {

enum : int {
    AL_SOURCE_RELATIVE = 0x202, AL_PITCH = 0x1003, AL_POSITION = 0x1004, AL_DIRECTION = 0x1005, AL_VELOCITY = 0x1006,
    AL_LOOPING = 0x1007, AL_BUFFER = 0x1009, AL_GAIN = 0x100A, AL_MIN_GAIN = 0x100D, AL_MAX_GAIN = 0x100E,
    AL_ORIENTATION = 0x100F, AL_SOURCE_STATE = 0x1010, AL_INITIAL = 0x1011, AL_PLAYING = 0x1012, AL_PAUSED = 0x1013,
    AL_STOPPED = 0x1014, AL_BUFFERS_QUEUED = 0x1015, AL_BUFFERS_PROCESSED = 0x1016, AL_REFERENCE_DISTANCE = 0x1020,
    AL_ROLLOFF_FACTOR = 0x1021, AL_MAX_DISTANCE = 0x1023, AL_SEC_OFFSET = 0x1024, AL_SAMPLE_OFFSET = 0x1025,
    AL_BYTE_OFFSET = 0x1026, AL_SOURCE_TYPE = 0x1027, AL_STATIC = 0x1028, AL_STREAMING = 0x1029, AL_UNDETERMINED = 0x1030,
    AL_FORMAT_MONO8 = 0x1100, AL_FORMAT_MONO16 = 0x1101, AL_FORMAT_STEREO8 = 0x1102, AL_FORMAT_STEREO16 = 0x1103,
    AL_INVALID_NAME = 0xA001, AL_INVALID_ENUM = 0xA002, AL_INVALID_VALUE = 0xA003, AL_INVALID_OPERATION = 0xA004,
    AL_VENDOR = 0xB001, AL_VERSION = 0xB002, AL_RENDERER = 0xB003, AL_EXTENSIONS = 0xB004,
    AL_INVERSE_DISTANCE = 0xD001, AL_INVERSE_DISTANCE_CLAMPED = 0xD002, AL_LINEAR_DISTANCE = 0xD003,
    AL_LINEAR_DISTANCE_CLAMPED = 0xD004, AL_EXPONENT_DISTANCE = 0xD005, AL_EXPONENT_DISTANCE_CLAMPED = 0xD006,
};
constexpr int OUT_RATE = 44100;

struct Buffer {
    std::vector<float> pcm;   // interleaved
    int channels = 1, freq = OUT_RATE;
    size_t frames() const { return pcm.size() / (size_t)channels; }
};
struct Source {
    std::deque<u32> queue;    // buffer ids; the static buffer is a queue of one
    size_t current = 0;       // index into queue
    double cursor = 0;        // frame position in queue[current]
    int state = AL_INITIAL, type = AL_UNDETERMINED;
    bool looping = false, relative = false;
    float gain = 1, pitch = 1, min_gain = 0, max_gain = 1, ref_dist = 1, rolloff = 1, max_dist = 3.4e38f;
    float pos[3] = {0, 0, 0}, vel[3] = {0, 0, 0}, dir[3] = {0, 0, 0};
};

std::recursive_mutex mu;
std::map<u32, Buffer> buffers;
std::map<u32, Source> sources;
u32 next_id = 1;
int last_error = 0;
int distance_model = AL_INVERSE_DISTANCE_CLAMPED;
float listener_gain = 1, listener_pos[3] = {0, 0, 0}, listener_vel[3] = {0, 0, 0};
float listener_ori[6] = {0, 0, -1, 0, 1, 0};
SDL_AudioStream *stream = nullptr;
std::vector<float> mixbuf;
int device_token, context_token;
bool have_context = false;
// audio report in tsto.log every 10 s of output for the first minute: what the game did and how loud the result was
struct Stats { int buffers = 0, plays = 0, suspends = 0, resumes = 0; float peak = 0, max_src_gain = 0; size_t frames = 0; } st;
void report(int frames_mixed, const float *out) {
    for (int i = 0; i < frames_mixed * 2; i++) st.peak = std::fmax(st.peak, std::fabs(out[i]));
    st.frames += (size_t)frames_mixed;
    if (st.frames < (size_t)OUT_RATE * 10) return;
    static int reports = 0;
    if (++reports > 6) { st = Stats(); return; }   // the first minute is enough to see sound works
    int playing = 0;
    for (auto &kv : sources) if (kv.second.state == AL_PLAYING) { playing++; st.max_src_gain = std::fmax(st.max_src_gain, kv.second.gain); }
    glog("[al] 10 s: %d buffers filled, %d plays, %d playing, peak %.3f, listener gain %.2f, top source gain %.2f, suspend %d resume %d\n",
         st.buffers, st.plays, playing, st.peak, listener_gain, st.max_src_gain, st.suspends, st.resumes);
    st = Stats();
}

void set_error(int e) { if (!last_error) last_error = e; }

float distance_gain(const Source &s, float dist) {
    float ref = s.ref_dist, mx = s.max_dist, ro = s.rolloff;
    switch (distance_model) {
    case 0: return 1;
    case AL_INVERSE_DISTANCE_CLAMPED: dist = std::fmax(ref, std::fmin(dist, mx)); [[fallthrough]];
    case AL_INVERSE_DISTANCE: return ref / (ref + ro * (dist - ref));
    case AL_LINEAR_DISTANCE_CLAMPED: dist = std::fmax(ref, std::fmin(dist, mx)); [[fallthrough]];
    case AL_LINEAR_DISTANCE: return mx > ref ? 1 - ro * (dist - ref) / (mx - ref) : 1;
    case AL_EXPONENT_DISTANCE_CLAMPED: dist = std::fmax(ref, std::fmin(dist, mx)); [[fallthrough]];
    case AL_EXPONENT_DISTANCE: return ref > 0 && dist > 0 ? std::pow(dist / ref, -ro) : 1;
    }
    return 1;
}

// left/right gains of a source for this listener
void source_gains(const Source &s, const Buffer &b, float &gl, float &gr) {
    float g = s.gain;
    gl = gr = 1;
    if (b.channels == 1) {
        float rel[3];
        for (int i = 0; i < 3; i++) rel[i] = s.relative ? s.pos[i] : s.pos[i] - listener_pos[i];
        float dist = std::sqrt(rel[0] * rel[0] + rel[1] * rel[1] + rel[2] * rel[2]);
        g *= std::fmax(0.f, distance_gain(s, dist));
        if (dist > 1e-4f) {
            // listener right vector = at x up
            const float *at = listener_ori, *up = listener_ori + 3;
            float right[3] = {at[1] * up[2] - at[2] * up[1], at[2] * up[0] - at[0] * up[2], at[0] * up[1] - at[1] * up[0]};
            float rl = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
            float pan = rl > 0 ? (rel[0] * right[0] + rel[1] * right[1] + rel[2] * right[2]) / (rl * dist) : 0;   // -1..1
            float a = (pan + 1) * 0.25f * 3.14159265f;   // equal-power
            gl = std::cos(a) * 1.41421356f;
            gr = std::sin(a) * 1.41421356f;
        }
    }
    g = std::fmin(std::fmax(g, s.min_gain), s.max_gain) * listener_gain;
    gl *= g;
    gr *= g;
}

void mix(float *out, int frames) {
    std::fill(out, out + frames * 2, 0.f);
    for (auto &kv : sources) {
        Source &s = kv.second;
        if (s.state != AL_PLAYING) continue;
        int f = 0;
        while (f < frames && s.state == AL_PLAYING) {
            if (s.current >= s.queue.size()) { s.state = AL_STOPPED; break; }
            auto bit = buffers.find(s.queue[s.current]);
            if (bit == buffers.end() || bit->second.frames() == 0) { s.current++; s.cursor = 0; continue; }
            const Buffer &b = bit->second;
            float gl, gr;
            source_gains(s, b, gl, gr);
            double step = (double)b.freq * std::fmax(s.pitch, 0.01f) / OUT_RATE;
            size_t n = b.frames();
            const float *p = b.pcm.data();
            for (; f < frames; f++) {
                size_t i = (size_t)s.cursor;
                if (i >= n) break;
                float t = (float)(s.cursor - (double)i);
                size_t j = i + 1 < n ? i + 1 : i;
                if (b.channels == 1) {
                    float v = p[i] + (p[j] - p[i]) * t;
                    out[f * 2] += v * gl;
                    out[f * 2 + 1] += v * gr;
                } else {
                    out[f * 2] += (p[i * 2] + (p[j * 2] - p[i * 2]) * t) * gl;
                    out[f * 2 + 1] += (p[i * 2 + 1] + (p[j * 2 + 1] - p[i * 2 + 1]) * t) * gr;
                }
                s.cursor += step;
            }
            if ((size_t)s.cursor >= n) {
                s.cursor -= (double)n;
                if (s.looping && s.queue.size() == 1) continue;
                s.current++;
                if (s.current >= s.queue.size()) {
                    if (s.looping && !s.queue.empty()) s.current = 0;
                    else { s.state = AL_STOPPED; s.cursor = 0; }
                }
            }
        }
    }
    for (int i = 0; i < frames * 2; i++) out[i] = std::fmax(-1.f, std::fmin(1.f, out[i]));
}

void SDLCALL feed(void *, SDL_AudioStream *st, int additional, int) {
    if (additional <= 0) return;
    int frames = additional / (int)(2 * sizeof(float));
    std::lock_guard<std::recursive_mutex> lk(mu);
    mixbuf.resize((size_t)frames * 2);
    mix(mixbuf.data(), frames);
    report(frames, mixbuf.data());
    SDL_PutAudioStreamData(st, mixbuf.data(), frames * 2 * (int)sizeof(float));
}

Source *src(u32 id) {
    auto it = sources.find(id);
    if (it == sources.end()) { set_error(AL_INVALID_NAME); return nullptr; }
    return &it->second;
}
size_t processed(const Source &s) {
    if (s.state == AL_STOPPED) return s.queue.size();
    if (s.state == AL_INITIAL) return 0;
    return std::min(s.current, s.queue.size());
}

// ---- alc ----
u64 alcOpenDevice(const char *) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    if (!stream) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) glog("[al] SDL audio: %s\n", SDL_GetError());
        SDL_AudioSpec spec{SDL_AUDIO_F32, 2, OUT_RATE};
        stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, feed, nullptr);
        if (stream) SDL_ResumeAudioStreamDevice(stream);
        glog("[al] audio output: %s\n", stream ? SDL_GetCurrentAudioDriver() : SDL_GetError());
    }
    return gptr(&device_token);
}
u8 alcCloseDevice(u64) { return 1; }
u64 alcCreateContext(u64, u64) { return gptr(&context_token); }
u8 alcMakeContextCurrent(u64 c) { have_context = c != 0; return 1; }
u64 alcGetCurrentContext() { return have_context ? gptr(&context_token) : 0; }
void alcDestroyContext(u64) {}
void alcSuspendContext(u64) { st.suspends++; glog("[al] suspend\n"); if (stream) SDL_PauseAudioStreamDevice(stream); }
void alcProcessContext(u64) { st.resumes++; if (stream) SDL_ResumeAudioStreamDevice(stream); }

// ---- al ----
int alGetError() { std::lock_guard<std::recursive_mutex> lk(mu); int e = last_error; last_error = 0; return e; }
const char *alGetString(int p) {
    switch (p) {
    case AL_VENDOR: return "TSTO PC port";
    case AL_VERSION: return "1.1";
    case AL_RENDERER: return "SDL3 mixer";
    case AL_EXTENSIONS: return "";
    }
    set_error(AL_INVALID_ENUM);
    return nullptr;
}
void alDistanceModel(int m) { std::lock_guard<std::recursive_mutex> lk(mu); distance_model = m; }
void alListenerf(int p, float v) { std::lock_guard<std::recursive_mutex> lk(mu); if (p == AL_GAIN) listener_gain = v; }
void alListener3f(int p, float x, float y, float z) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    float *d = p == AL_POSITION ? listener_pos : p == AL_VELOCITY ? listener_vel : nullptr;
    if (!d) { set_error(AL_INVALID_ENUM); return; }
    d[0] = x; d[1] = y; d[2] = z;
}
void alListenerfv(int p, const float *v) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    if (!v) return;
    if (p == AL_ORIENTATION) for (int i = 0; i < 6; i++) listener_ori[i] = v[i];
    else if (p == AL_POSITION || p == AL_VELOCITY) alListener3f(p, v[0], v[1], v[2]);
    else if (p == AL_GAIN) listener_gain = v[0];
}
void alGetListener3f(int p, float *x, float *y, float *z) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    const float *d = p == AL_POSITION ? listener_pos : p == AL_VELOCITY ? listener_vel : nullptr;
    if (!d) { set_error(AL_INVALID_ENUM); return; }
    if (x) *x = d[0];
    if (y) *y = d[1];
    if (z) *z = d[2];
}

void alGenBuffers(int n, u32 *ids) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    for (int i = 0; i < n; i++) { ids[i] = next_id++; buffers[ids[i]]; }
}
void alDeleteBuffers(int n, const u32 *ids) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    for (int i = 0; i < n; i++) buffers.erase(ids[i]);
}
void alBufferData(u32 id, int fmt, const void *data, int size, int freq) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    auto it = buffers.find(id);
    if (it == buffers.end()) { set_error(AL_INVALID_NAME); return; }
    Buffer &b = it->second;
    bool is16 = fmt == AL_FORMAT_MONO16 || fmt == AL_FORMAT_STEREO16;
    b.channels = fmt == AL_FORMAT_STEREO8 || fmt == AL_FORMAT_STEREO16 ? 2 : 1;
    if (fmt < AL_FORMAT_MONO8 || fmt > AL_FORMAT_STEREO16 || size < 0 || freq <= 0) { set_error(AL_INVALID_VALUE); return; }
    b.freq = freq;
    st.buffers++;
    size_t n = is16 ? (size_t)size / 2 : (size_t)size;
    n -= n % (size_t)b.channels;
    b.pcm.resize(n);
    if (is16) for (size_t i = 0; i < n; i++) { i16 v; memcpy(&v, (const u8 *)data + i * 2, 2); b.pcm[i] = v / 32768.f; }
    else for (size_t i = 0; i < n; i++) b.pcm[i] = (((const u8 *)data)[i] - 128) / 128.f;
}

void alGenSources(int n, u32 *ids) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    for (int i = 0; i < n; i++) { ids[i] = next_id++; sources[ids[i]]; }
}
void alDeleteSources(int n, const u32 *ids) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    for (int i = 0; i < n; i++) sources.erase(ids[i]);
}
void alSourcePlay(u32 id) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    Source *s = src(id);
    if (!s) return;
    if (s->state != AL_PAUSED) { s->current = 0; s->cursor = 0; }
    s->state = AL_PLAYING;
    st.plays++;
}
void alSourcePause(u32 id) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    if (Source *s = src(id)) if (s->state == AL_PLAYING) s->state = AL_PAUSED;
}
void alSourceStop(u32 id) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    if (Source *s = src(id)) if (s->state != AL_INITIAL) { s->state = AL_STOPPED; s->cursor = 0; }
}
void alSourceRewind(u32 id) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    if (Source *s = src(id)) { s->state = AL_INITIAL; s->current = 0; s->cursor = 0; }
}
void alSourcei(u32 id, int p, int v) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    Source *s = src(id);
    if (!s) return;
    switch (p) {
    case AL_BUFFER:
        if (s->state == AL_PLAYING || s->state == AL_PAUSED) { set_error(AL_INVALID_OPERATION); return; }
        s->queue.clear();
        if (v) s->queue.push_back((u32)v);
        s->type = v ? AL_STATIC : AL_UNDETERMINED;
        s->current = 0;
        s->cursor = 0;
        break;
    case AL_LOOPING: s->looping = v != 0; break;
    case AL_SOURCE_RELATIVE: s->relative = v != 0; break;
    case AL_SAMPLE_OFFSET: s->cursor = v; break;
    case AL_REFERENCE_DISTANCE: s->ref_dist = (float)v; break;
    case AL_MAX_DISTANCE: s->max_dist = (float)v; break;
    case AL_ROLLOFF_FACTOR: s->rolloff = (float)v; break;
    default: break;   // cone and other settings: ignored
    }
}
void alSourcef(u32 id, int p, float v) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    Source *s = src(id);
    if (!s) return;
    switch (p) {
    case AL_GAIN: s->gain = v; break;
    case AL_PITCH: s->pitch = v; break;
    case AL_MIN_GAIN: s->min_gain = v; break;
    case AL_MAX_GAIN: s->max_gain = v; break;
    case AL_REFERENCE_DISTANCE: s->ref_dist = v; break;
    case AL_ROLLOFF_FACTOR: s->rolloff = v; break;
    case AL_MAX_DISTANCE: s->max_dist = v; break;
    case AL_SEC_OFFSET:
        if (s->current < s->queue.size()) {
            auto b = buffers.find(s->queue[s->current]);
            if (b != buffers.end()) s->cursor = v * b->second.freq;
        }
        break;
    default: break;
    }
}
void alSource3f(u32 id, int p, float x, float y, float z) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    Source *s = src(id);
    if (!s) return;
    float *d = p == AL_POSITION ? s->pos : p == AL_VELOCITY ? s->vel : p == AL_DIRECTION ? s->dir : nullptr;
    if (d) { d[0] = x; d[1] = y; d[2] = z; }
}
void alGetSourcei(u32 id, int p, int *v) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    Source *s = src(id);
    if (!s || !v) return;
    switch (p) {
    case AL_SOURCE_STATE: *v = s->state; break;
    case AL_BUFFERS_QUEUED: *v = (int)s->queue.size(); break;
    case AL_BUFFERS_PROCESSED: *v = (int)processed(*s); break;
    case AL_BUFFER: *v = s->queue.empty() ? 0 : (int)s->queue[std::min(s->current, s->queue.size() - 1)]; break;
    case AL_LOOPING: *v = s->looping; break;
    case AL_SOURCE_RELATIVE: *v = s->relative; break;
    case AL_SOURCE_TYPE: *v = s->type; break;
    case AL_SAMPLE_OFFSET: *v = (int)s->cursor; break;
    case AL_BYTE_OFFSET: {
        int ch = 1;
        if (s->current < s->queue.size()) { auto b = buffers.find(s->queue[s->current]); if (b != buffers.end()) ch = b->second.channels; }
        *v = (int)s->cursor * ch * 2;
        break;
    }
    default: set_error(AL_INVALID_ENUM); break;
    }
}
void alGetSourcef(u32 id, int p, float *v) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    Source *s = src(id);
    if (!s || !v) return;
    switch (p) {
    case AL_GAIN: *v = s->gain; break;
    case AL_PITCH: *v = s->pitch; break;
    case AL_MIN_GAIN: *v = s->min_gain; break;
    case AL_MAX_GAIN: *v = s->max_gain; break;
    case AL_REFERENCE_DISTANCE: *v = s->ref_dist; break;
    case AL_ROLLOFF_FACTOR: *v = s->rolloff; break;
    case AL_MAX_DISTANCE: *v = s->max_dist; break;
    case AL_SEC_OFFSET: {
        float f = OUT_RATE;
        if (s->current < s->queue.size()) { auto b = buffers.find(s->queue[s->current]); if (b != buffers.end()) f = (float)b->second.freq; }
        *v = (float)(s->cursor / f);
        break;
    }
    default: set_error(AL_INVALID_ENUM); break;
    }
}
void alGetSourcefv(u32 id, int p, float *v) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    Source *s = src(id);
    if (!s || !v) return;
    const float *d = p == AL_POSITION ? s->pos : p == AL_VELOCITY ? s->vel : p == AL_DIRECTION ? s->dir : nullptr;
    if (d) { v[0] = d[0]; v[1] = d[1]; v[2] = d[2]; return; }
    alGetSourcef(id, p, v);
}
void alSourceQueueBuffers(u32 id, int n, const u32 *ids) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    Source *s = src(id);
    if (!s) return;
    if (s->type == AL_STATIC) { set_error(AL_INVALID_OPERATION); return; }
    s->type = AL_STREAMING;
    for (int i = 0; i < n; i++) s->queue.push_back(ids[i]);
}
void alSourceUnqueueBuffers(u32 id, int n, u32 *ids) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    Source *s = src(id);
    if (!s) return;
    if ((size_t)n > processed(*s)) { set_error(AL_INVALID_VALUE); return; }
    for (int i = 0; i < n; i++) {
        ids[i] = s->queue.front();
        s->queue.pop_front();
        if (s->current > 0) s->current--;
    }
    if (s->queue.empty()) s->type = AL_UNDETERMINED;
}

}   // namespace

void register_openal() {
#define AL(name) HOSTF(#name, name)
    AL(alcOpenDevice); AL(alcCloseDevice); AL(alcCreateContext); AL(alcMakeContextCurrent); AL(alcGetCurrentContext);
    AL(alcDestroyContext); AL(alcSuspendContext); AL(alcProcessContext);
    AL(alGetError); AL(alGetString); AL(alDistanceModel); AL(alListenerf); AL(alListener3f); AL(alListenerfv);
    AL(alGetListener3f); AL(alGenBuffers); AL(alDeleteBuffers); AL(alBufferData); AL(alGenSources); AL(alDeleteSources);
    AL(alSourcePlay); AL(alSourcePause); AL(alSourceStop); AL(alSourceRewind); AL(alSourcei); AL(alSourcef);
    AL(alSource3f); AL(alGetSourcei); AL(alGetSourcef); AL(alGetSourcefv); AL(alSourceQueueBuffers);
    AL(alSourceUnqueueBuffers);
#undef AL
}
