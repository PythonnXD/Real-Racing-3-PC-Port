#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <vector>

struct IMFSourceReader;

// Lightweight in-window MP4 (H.264 + AAC) player backed by Windows Media Foundation
// and SDL2 audio queue (zero external dependencies).
class MoviePlayerWin {
public:
    MoviePlayerWin() = default;
    ~MoviePlayerWin();

    MoviePlayerWin(const MoviePlayerWin&) = delete;
    MoviePlayerWin& operator=(const MoviePlayerWin&) = delete;

    // Opens a local video file (e.g. SpeedRush_TV_commercial.mp4) and decodes the first frame.
    bool Open(const std::filesystem::path& path, bool enable_audio = true);
    void Close();

    bool IsPlaying() const { return active_; }
    bool IsPaused() const { return paused_; }
    void SetPaused(bool paused);

    // Advances audio queue and decodes video frames according to playback clock.
    // Returns false once playback has reached EOF (and audio has drained).
    bool Update(bool* out_new_frame = nullptr);

    // Elapsed playback seconds (excluding paused time) for skip grace window.
    double ElapsedSeconds() const;

    const uint8_t* FrameBgra() const { return frame_bgra_.empty() ? nullptr : frame_bgra_.data(); }
    int Width() const { return video_w_; }
    int Height() const { return video_h_; }
    bool HasAudio() const { return has_audio_; }
    int AudioSampleRate() const { return audio_rate_; }
    int AudioChannels() const { return audio_channels_; }
    size_t AudioBytesDecoded() const { return audio_bytes_decoded_; }

private:
    bool RefreshVideoFormat();
    bool ReadNextVideoFrame();
    bool ReadNextAudioChunk();

    IMFSourceReader* reader_ = nullptr;
    bool com_inited_ = false;
    bool mf_inited_ = false;
    bool active_ = false;
    bool paused_ = false;
    bool video_eof_ = false;
    bool audio_eof_ = false;
    bool has_audio_ = false;
    bool enable_audio_ = true;

    int video_w_ = 0;
    int video_h_ = 0;
    int video_stride_ = 0;
    std::vector<uint8_t> frame_bgra_;
    double next_video_pts_ = -1.0;

    uint32_t audio_dev_ = 0;
    int audio_rate_ = 0;
    int audio_channels_ = 0;
    int audio_bytes_per_sec_ = 0;
    size_t audio_bytes_decoded_ = 0;

    std::chrono::steady_clock::time_point start_t_{};
    std::chrono::steady_clock::time_point pause_t_{};
    double paused_accum_sec_ = 0.0;
};
