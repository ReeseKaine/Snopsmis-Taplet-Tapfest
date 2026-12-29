// video_mf.cpp -- video decoding on Windows with Media Foundation (part of Windows: the game's
// MP4 files are H.264 + AAC). A source reader converts the picture to RGB32 and the sound to
// float samples; see video.h.
#ifdef _WIN32
#include "video.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <cstring>
#include <map>

namespace {
template <class T> struct Com {
    T *p = nullptr;
    ~Com() { if (p) p->Release(); }
    T **operator&() { if (p) { p->Release(); p = nullptr; } return &p; }
    T *operator->() const { return p; }
};

std::wstring wide(const std::string &s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    for (auto &c : w) if (c == L'/') c = L'\\';
    return w;
}

struct VideoFormat { UINT32 w = 0, h = 0; LONG stride = 0; };
bool video_format(IMFSourceReader *rd, VideoFormat &f) {
    Com<IMFMediaType> t;
    if (FAILED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &t))) return false;
    if (FAILED(MFGetAttributeSize(t.p, MF_MT_FRAME_SIZE, &f.w, &f.h)) || !f.w || !f.h) return false;
    UINT32 st = 0;
    if (SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &st))) f.stride = (LONG)st;
    else f.stride = (LONG)f.w * 4;
    // the visible part, when the coded picture is padded (1088 rows for 1080, ...)
    MFVideoArea area;
    UINT32 sz = 0;
    if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8 *)&area, sizeof area, &sz)) && sz == sizeof area &&
        area.Area.cx > 0 && area.Area.cy > 0 && (UINT32)area.Area.cx <= f.w && (UINT32)area.Area.cy <= f.h) {
        f.w = (UINT32)area.Area.cx;
        f.h = (UINT32)area.Area.cy;
    }
    return true;
}
}  // namespace

bool video_decode(const std::string &path, VideoSink &sink, std::string &err) {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        err = "Media Foundation is not available (Windows N editions need the Media Feature Pack)";
        if (SUCCEEDED(co)) CoUninitialize();
        return false;
    }
    bool ok = false;
    {
        Com<IMFAttributes> at;
        Com<IMFSourceReader> rd;
        MFCreateAttributes(&at, 2);
        at->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);   // YUV -> RGB32
        HRESULT hr = MFCreateSourceReaderFromURL(wide(path).c_str(), at.p, &rd);
        if (FAILED(hr)) { char b[64]; snprintf(b, sizeof b, "cannot open it (error %08lx)", (unsigned long)hr); err = b; goto done; }
        {
            Com<IMFMediaType> vt;
            MFCreateMediaType(&vt);
            vt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            vt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            hr = rd->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, vt.p);
            if (FAILED(hr)) { char b[64]; snprintf(b, sizeof b, "no picture decoder (error %08lx)", (unsigned long)hr); err = b; goto done; }
        }
        bool has_audio = false;
        UINT32 rate = 0, ch = 0;
        {
            Com<IMFMediaType> t;
            MFCreateMediaType(&t);
            t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            t->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
            if (SUCCEEDED(rd->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, t.p))) {
                Com<IMFMediaType> cur;
                if (SUCCEEDED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) &&
                    SUCCEEDED(cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch)) &&
                    SUCCEEDED(cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate)) && ch && rate)
                    has_audio = true;
            }
        }
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        if (has_audio) rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
        VideoFormat vf;
        if (!video_format(rd.p, vf)) { err = "no picture size"; goto done; }

        std::map<DWORD, bool> is_video;   // stream index -> picture (true) or sound
        bool video_end = false, audio_end = !has_audio;
        while (!sink.stopping() && !(video_end && audio_end)) {
            DWORD idx = 0, flags = 0;
            LONGLONG ts = 0;
            Com<IMFSample> smp;
            hr = rd->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &idx, &flags, &ts, &smp);
            if (FAILED(hr)) { char b[64]; snprintf(b, sizeof b, "decoding failed (error %08lx)", (unsigned long)hr); err = b; break; }
            auto it = is_video.find(idx);
            if (it == is_video.end()) {
                Com<IMFMediaType> t;
                GUID major = {};
                if (SUCCEEDED(rd->GetCurrentMediaType(idx, &t))) t->GetGUID(MF_MT_MAJOR_TYPE, &major);
                it = is_video.emplace(idx, major == MFMediaType_Video).first;
            }
            bool video = it->second;
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { (video ? video_end : audio_end) = true; continue; }
            if (video && (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)) video_format(rd.p, vf);
            if (!smp.p) continue;
            Com<IMFMediaBuffer> buf;
            if (FAILED(smp->ConvertToContiguousBuffer(&buf))) continue;
            BYTE *d = nullptr;
            DWORD len = 0;
            if (FAILED(buf->Lock(&d, nullptr, &len))) continue;
            if (video) {
                LONG as = vf.stride < 0 ? -vf.stride : vf.stride;
                if ((size_t)len >= (size_t)as * vf.h && as >= (LONG)vf.w * 4) {
                    std::vector<u8> rgba((size_t)vf.w * vf.h * 4);
                    for (UINT32 y = 0; y < vf.h; y++) {
                        const BYTE *s = d + (size_t)(vf.stride < 0 ? vf.h - 1 - y : y) * as;   // negative stride: bottom row first
                        u8 *o = &rgba[(size_t)y * vf.w * 4];
                        for (UINT32 x = 0; x < vf.w; x++, s += 4, o += 4) { o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o[3] = 255; }   // BGRX -> RGBA
                    }
                    buf->Unlock();
                    if (!sink.frame((int)vf.w, (int)vf.h, ts / 1e7, std::move(rgba))) break;
                    continue;
                }
            } else {
                sink.audio((int)rate, (int)ch, (const float *)d, len / (4 * ch));
            }
            buf->Unlock();
        }
        ok = err.empty();
    }
done:
    MFShutdown();
    if (SUCCEEDED(co)) CoUninitialize();
    return ok;
}
#endif
