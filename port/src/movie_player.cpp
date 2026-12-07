#include "movie_player.h"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

} // namespace

MoviePlayerWin::~MoviePlayerWin() {
    Close();
}

void MoviePlayerWin::Close() {
    active_ = false;
    paused_ = false;
    video_eof_ = false;
    audio_eof_ = false;
    has_audio_ = false;
    next_video_pts_ = -1.0;
    video_w_ = 0;
    video_h_ = 0;
    video_stride_ = 0;
    frame_bgra_.clear();
    audio_rate_ = 0;
    audio_channels_ = 0;
    audio_bytes_per_sec_ = 0;
    audio_bytes_decoded_ = 0;
    paused_accum_sec_ = 0.0;

    if (audio_dev_ != 0) {
        SDL_ClearQueuedAudio(audio_dev_);
        SDL_CloseAudioDevice(audio_dev_);
        audio_dev_ = 0;
    }
    SafeRelease(reader_);
    if (mf_inited_) {
        MFShutdown();
        mf_inited_ = false;
    }
    if (com_inited_) {
        CoUninitialize();
        com_inited_ = false;
    }
}

bool MoviePlayerWin::RefreshVideoFormat() {
    if (!reader_) return false;
    IMFMediaType* cur = nullptr;
    HRESULT hr = reader_->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur);
    if (FAILED(hr) || !cur) return false;

    UINT32 w = 0, h = 0;
    hr = MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &w, &h);
    if (FAILED(hr) || w == 0 || h == 0 || w > 4096 || h > 4096) {
        SafeRelease(cur);
        return false;
    }

    LONG stride = 0;
    UINT32 stride_attr = 0;
    if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride_attr))) {
        stride = static_cast<LONG>(stride_attr);
    } else {
        if (FAILED(MFGetStrideForBitmapInfoHeader(MFVideoFormat_RGB32.Data1, w, &stride))) {
            stride = static_cast<LONG>(w * 4);
        }
    }
    SafeRelease(cur);

    video_w_ = static_cast<int>(w);
    video_h_ = static_cast<int>(h);
    video_stride_ = static_cast<int>(stride);
    frame_bgra_.resize(static_cast<size_t>(video_w_) * static_cast<size_t>(video_h_) * 4u, 0);
    return true;
}

bool MoviePlayerWin::Open(const std::filesystem::path& path, bool enable_audio) {
    Close();
    enable_audio_ = enable_audio;

    std::error_code ec;
    if (path.empty() || !std::filesystem::is_regular_file(path, ec)) {
        return false;
    }

    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr)) {
        com_inited_ = true;
    } else if (hr != RPC_E_CHANGED_MODE) {
        return false;
    }

    hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        Close();
        return false;
    }
    mf_inited_ = true;

    IMFAttributes* attrs = nullptr;
    hr = MFCreateAttributes(&attrs, 2);
    if (FAILED(hr) || !attrs) {
        Close();
        return false;
    }
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    const std::wstring wpath = path.wstring();
    hr = MFCreateSourceReaderFromURL(wpath.c_str(), attrs, &reader_);
    SafeRelease(attrs);
    if (FAILED(hr) || !reader_) {
        Close();
        return false;
    }

    // Configure video stream -> 32-bit BGRA (RGB32)
    reader_->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = reader_->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    if (FAILED(hr)) {
        Close();
        return false;
    }
    {
        IMFMediaType* vtype = nullptr;
        if (FAILED(MFCreateMediaType(&vtype)) || !vtype) {
            Close();
            return false;
        }
        vtype->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vtype->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        hr = reader_->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, vtype);
        SafeRelease(vtype);
        if (FAILED(hr)) {
            Close();
            return false;
        }
    }
    if (!RefreshVideoFormat()) {
        Close();
        return false;
    }

    // Configure optional audio stream -> 16-bit PCM
    if (SUCCEEDED(reader_->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE))) {
        IMFMediaType* atype = nullptr;
        if (SUCCEEDED(MFCreateMediaType(&atype)) && atype) {
            atype->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            atype->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            atype->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            if (SUCCEEDED(reader_->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, atype))) {
                IMFMediaType* cur_a = nullptr;
                if (SUCCEEDED(reader_->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur_a)) && cur_a) {
                    UINT32 ch = 0, rate = 0, bps = 16;
                    cur_a->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
                    cur_a->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
                    cur_a->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bps);
                    SafeRelease(cur_a);
                    if (ch >= 1 && ch <= 8 && rate >= 8000 && rate <= 192000 && bps == 16) {
                        has_audio_ = true;
                        audio_channels_ = static_cast<int>(ch);
                        audio_rate_ = static_cast<int>(rate);
                        audio_bytes_per_sec_ = audio_rate_ * audio_channels_ * 2;
                        if (enable_audio_ && SDL_WasInit(SDL_INIT_AUDIO) != 0) {
                            SDL_AudioSpec want{};
                            want.freq = audio_rate_;
                            want.format = AUDIO_S16LSB;
                            want.channels = static_cast<Uint8>(audio_channels_);
                            want.samples = 1024;
                            SDL_AudioSpec have{};
                            audio_dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
                            if (audio_dev_ != 0) {
                                SDL_PauseAudioDevice(audio_dev_, 0);
                            }
                        }
                    }
                }
            }
            SafeRelease(atype);
        }
    }
    if (!has_audio_) {
        reader_->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, FALSE);
        audio_eof_ = true;
    }

    // Prime first video frame and initial audio buffer
    if (!ReadNextVideoFrame()) {
        Close();
        return false;
    }
    if (has_audio_) {
        for (int i = 0; i < 6 && !audio_eof_; ++i) {
            if (!ReadNextAudioChunk()) break;
            if (audio_dev_ != 0 &&
                static_cast<int>(SDL_GetQueuedAudioSize(audio_dev_)) >= audio_bytes_per_sec_ / 4) {
                break;
            }
        }
    }

    start_t_ = std::chrono::steady_clock::now();
    paused_accum_sec_ = 0.0;
    paused_ = false;
    active_ = true;
    return true;
}

bool MoviePlayerWin::ReadNextVideoFrame() {
    if (!reader_ || video_eof_) return false;
    for (int tries = 0; tries < 16; ++tries) {
        DWORD stream_idx = 0;
        DWORD flags = 0;
        LONGLONG ts_100ns = 0;
        IMFSample* sample = nullptr;
        HRESULT hr = reader_->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                         &stream_idx, &flags, &ts_100ns, &sample);
        if (FAILED(hr)) {
            SafeRelease(sample);
            video_eof_ = true;
            return false;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            RefreshVideoFormat();
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            SafeRelease(sample);
            video_eof_ = true;
            return false;
        }
        if (!sample) continue;

        IMFMediaBuffer* buf = nullptr;
        hr = sample->ConvertToContiguousBuffer(&buf);
        if (SUCCEEDED(hr) && buf) {
            BYTE* src = nullptr;
            DWORD max_len = 0, cur_len = 0;
            if (SUCCEEDED(buf->Lock(&src, &max_len, &cur_len)) && src && video_w_ > 0 && video_h_ > 0) {
                const int abs_stride = std::abs(video_stride_) > 0 ? std::abs(video_stride_) : (video_w_ * 4);
                const size_t row_bytes = static_cast<size_t>(video_w_) * 4u;
                const size_t needed = static_cast<size_t>(abs_stride) * static_cast<size_t>(video_h_);
                if (cur_len >= needed) {
                    const bool bottom_up = (video_stride_ < 0);
                    for (int y = 0; y < video_h_; ++y) {
                        const int src_y = bottom_up ? (video_h_ - 1 - y) : y;
                        std::memcpy(frame_bgra_.data() + static_cast<size_t>(y) * row_bytes,
                                    src + static_cast<size_t>(src_y) * static_cast<size_t>(abs_stride),
                                    row_bytes);
                    }
                    next_video_pts_ = static_cast<double>(ts_100ns) * 1e-7;
                    buf->Unlock();
                    SafeRelease(buf);
                    SafeRelease(sample);
                    return true;
                }
                buf->Unlock();
            }
            SafeRelease(buf);
        }
        SafeRelease(sample);
    }
    return false;
}

bool MoviePlayerWin::ReadNextAudioChunk() {
    if (!reader_ || !has_audio_ || audio_eof_) return false;
    DWORD stream_idx = 0;
    DWORD flags = 0;
    LONGLONG ts_100ns = 0;
    IMFSample* sample = nullptr;
    HRESULT hr = reader_->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0,
                                     &stream_idx, &flags, &ts_100ns, &sample);
    if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
        SafeRelease(sample);
        audio_eof_ = true;
        return false;
    }
    if (!sample) return true;

    IMFMediaBuffer* buf = nullptr;
    if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
        BYTE* src = nullptr;
        DWORD max_len = 0, cur_len = 0;
        if (SUCCEEDED(buf->Lock(&src, &max_len, &cur_len)) && src && cur_len > 0) {
            audio_bytes_decoded_ += cur_len;
            if (audio_dev_ != 0) {
                SDL_QueueAudio(audio_dev_, src, cur_len);
            }
            buf->Unlock();
        }
        SafeRelease(buf);
    }
    SafeRelease(sample);
    return true;
}

void MoviePlayerWin::SetPaused(bool paused) {
    if (!active_ || paused_ == paused) return;
    paused_ = paused;
    if (paused_) {
        pause_t_ = std::chrono::steady_clock::now();
        if (audio_dev_ != 0) SDL_PauseAudioDevice(audio_dev_, 1);
    } else {
        paused_accum_sec_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - pause_t_).count();
        if (audio_dev_ != 0) SDL_PauseAudioDevice(audio_dev_, 0);
    }
}

double MoviePlayerWin::ElapsedSeconds() const {
    if (!active_) return 0.0;
    const auto now = paused_ ? pause_t_ : std::chrono::steady_clock::now();
    return std::max(0.0, std::chrono::duration<double>(now - start_t_).count() - paused_accum_sec_);
}

bool MoviePlayerWin::Update(bool* out_new_frame) {
    if (out_new_frame) *out_new_frame = false;
    if (!active_) return false;
    if (paused_) return true;

    // Keep ~250ms of decoded PCM queued ahead in SDL audio
    if (has_audio_ && !audio_eof_) {
        const uint32_t target = (audio_dev_ != 0)
                                    ? static_cast<uint32_t>(std::max(16384, audio_bytes_per_sec_ / 4))
                                    : 0u;
        for (int i = 0; i < 8 && !audio_eof_; ++i) {
            if (audio_dev_ != 0 && SDL_GetQueuedAudioSize(audio_dev_) >= target) break;
            if (!ReadNextAudioChunk()) break;
            if (audio_dev_ == 0) break; // headless mode: decode 1 chunk per update
        }
    }

    const double elapsed = ElapsedSeconds();
    bool got_frame = false;
    int steps = 0;
    while (!video_eof_ && next_video_pts_ <= elapsed && steps < 6) {
        if (!ReadNextVideoFrame()) break;
        got_frame = true;
        ++steps;
    }
    if (out_new_frame) *out_new_frame = got_frame;

    const bool audio_done = (!has_audio_) ||
                            (audio_eof_ && (audio_dev_ == 0 || SDL_GetQueuedAudioSize(audio_dev_) == 0));
    if (video_eof_ && audio_done) {
        Close();
        return false;
    }
    return true;
}
