#pragma once

#include <sdkconfig.h>

#if CONFIG_HI_YAKA_SPEECH_INTERRUPT

#include <driver/i2s_common.h>
#include <esp_aec.h>
#include <esp_vad.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

// Capture physical playback and microphone samples at the same I2S clock.
// The shared audio input task remains responsible for reading and running AEC.
class HiYaKaBargeIn {
public:
    ~HiYaKaBargeIn();

    const i2s_event_callbacks_t& callbacks() const;
    bool Start();
    void Stop();
    // The first successful call returns the speech pre-roll. Later calls
    // return each cleaned frame until Stop().
    bool DetectPlaybackSpeech(std::vector<int16_t>& data);

private:
    static constexpr unsigned kDmaSamples = 240;
    static constexpr unsigned kBlocks = 4;
    static constexpr unsigned kAecSamples = 512;
    static constexpr int kSampleRate = 16000;
    static constexpr unsigned kVadFrameMs = 20;
    static constexpr unsigned kVadSamples = kSampleRate * kVadFrameMs / 1000;
    static constexpr unsigned kHistorySamples = kSampleRate * 240 / 1000;

    struct Block {
        uint32_t end_us;
        int16_t samples[kDmaSamples];
    };
    struct Capture {
        Block blocks[kBlocks];
        std::atomic<uint32_t> read{0};
        std::atomic<uint32_t> write{0};
    };
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    static_assert(std::atomic<bool>::is_always_lock_free);

    static bool OnReceive(i2s_chan_handle_t, i2s_event_data_t*, void* context);
    static bool OnSent(i2s_chan_handle_t, i2s_event_data_t*, void* context);
    static void Push(Capture& capture, const i2s_event_data_t& event, bool transmit);
    static const Block* Front(Capture& capture);
    static void Pop(Capture& capture);
    enum class SpeechEvidence { Quiet, SpeakerEcho, NearEnd };
    SpeechEvidence ClassifySpeechFrame();
    bool FeedSpeechDetector(bool eligible);
    void AppendSpeechHistory(bool keep_audio);
    void ResetSpeechEvidence();

    Capture rx_{};
    Capture tx_{};
    std::atomic<bool> active_{false};
    std::mutex mutex_;
    aec_handle_t* aec_ = nullptr;
    vad_handle_t vad_ = nullptr;
    std::unique_ptr<int16_t[]> speech_history_;
    alignas(16) int16_t microphone_[kAecSamples]{};
    alignas(16) int16_t reference_history_[2 * kAecSamples]{};
    alignas(16) int16_t cleaned_[kAecSamples]{};
    int16_t vad_frame_[kVadSamples]{};
    unsigned block_offset_ = 0;
    unsigned frame_samples_ = 0;
    unsigned vad_samples_ = 0;
    unsigned speech_frames_ = 0;
    unsigned history_next_ = 0;
    unsigned history_count_ = 0;
    uint32_t last_rx_end_ = 0;
    uint32_t last_tx_end_ = 0;
    bool previous_pair_ = false;
    bool vad_frame_eligible_ = true;
    bool speech_detected_ = false;
    unsigned processed_frames_ = 0;
    unsigned warmup_frames_ = 0;
    unsigned unpaired_blocks_ = 0;
    unsigned echo_frames_ = 0;
    unsigned reference_frames_ = 0;
    uint32_t last_reference_power_ = 0;
    uint32_t last_microphone_power_ = 0;
    uint32_t last_residual_power_ = 0;
    uint32_t max_process_us_ = 0;
};

#endif
