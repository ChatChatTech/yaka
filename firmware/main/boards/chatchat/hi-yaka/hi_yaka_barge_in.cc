#include "hi_yaka_barge_in.h"

#if CONFIG_HI_YAKA_SPEECH_INTERRUPT

#include "audio_codec.h"

#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <algorithm>
#include <cstring>
#include <new>

namespace {
constexpr char kTag[] = "HiYaKaBargeIn";
constexpr int kAcousticFilterBlocks = 2;
constexpr int kWarmupFrames = 12;
constexpr unsigned kRequiredSpeechFrames = 6;
}  // namespace

HiYaKaBargeIn::~HiYaKaBargeIn() { Stop(); }

const i2s_event_callbacks_t& HiYaKaBargeIn::callbacks() const {
    static const i2s_event_callbacks_t callbacks = [] {
        i2s_event_callbacks_t result{};
        result.on_recv = OnReceive;
        result.on_sent = OnSent;
        return result;
    }();
    return callbacks;
}

bool HiYaKaBargeIn::Start() {
    static_assert(kDmaSamples == AUDIO_CODEC_DMA_FRAME_NUM);
    static_assert(kAecSamples == kSampleRate * AEC_FRAME_LENGTH_MS / 1000);
    std::lock_guard lock(mutex_);
    if (aec_ != nullptr)
        return true;
    constexpr size_t kMeasuredSpeechHeapBudget = 60 * 1024;
    constexpr size_t kMinimumPlaybackHeap = 24 * 1024;
    constexpr size_t kMinimumContiguousPlaybackHeap = 10 * 1024;
    constexpr auto kInternalRam = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const auto free_before = heap_caps_get_free_size(kInternalRam);
    const auto largest_before = heap_caps_get_largest_free_block(kInternalRam);
    // The C6 vendor AEC uses unchecked allocations during construction.
    if (free_before < kMeasuredSpeechHeapBudget + kMinimumPlaybackHeap ||
        largest_before < kMinimumContiguousPlaybackHeap) {
        ESP_LOGW(kTag, "Speech detection skipped before allocation: free=%zu largest=%zu",
                 free_before, largest_before);
        return false;
    }
    speech_history_.reset(new (std::nothrow) int16_t[kHistorySamples]);
    if (!speech_history_) {
        ESP_LOGW(kTag, "Speech pre-roll unavailable: internal heap before=%zu", free_before);
        return false;
    }
    constexpr size_t kAecLargestAllocationAndOverhead = 4352;
    if (heap_caps_get_largest_free_block(kInternalRam) < kAecLargestAllocationAndOverhead) {
        speech_history_.reset();
        ESP_LOGW(kTag, "Speech detection skipped: fragmented allocation space after pre-roll");
        return false;
    }
    aec_ = aec_create(kSampleRate, kAcousticFilterBlocks, 1, AEC_MODE_SR_LOW_COST);
    if (aec_ == nullptr || aec_get_chunksize(aec_) != kAecSamples) {
        if (aec_ != nullptr)
            aec_destroy(aec_);
        aec_ = nullptr;
        speech_history_.reset();
        ESP_LOGW(kTag, "AEC unavailable: internal heap before=%zu", free_before);
        return false;
    }
    vad_ = vad_create(VAD_MODE_2);
    if (vad_ == nullptr) {
        aec_destroy(aec_);
        aec_ = nullptr;
        speech_history_.reset();
        ESP_LOGW(kTag, "Speech detector unavailable: internal heap before=%zu", free_before);
        return false;
    }
    const auto free = heap_caps_get_free_size(kInternalRam);
    const auto largest = heap_caps_get_largest_free_block(kInternalRam);
    if (free < kMinimumPlaybackHeap || largest < kMinimumContiguousPlaybackHeap) {
        vad_destroy(vad_);
        vad_ = nullptr;
        aec_destroy(aec_);
        aec_ = nullptr;
        speech_history_.reset();
        ESP_LOGW(kTag, "Speech detection skipped to preserve playback: free=%zu largest=%zu", free,
                 largest);
        return false;
    }
    rx_.read.store(rx_.write.load(std::memory_order_relaxed), std::memory_order_relaxed);
    tx_.read.store(tx_.write.load(std::memory_order_relaxed), std::memory_order_relaxed);
    block_offset_ = 0;
    frame_samples_ = 0;
    previous_pair_ = false;
    processed_frames_ = 0;
    speech_detected_ = false;
    ResetSpeechEvidence();
    unpaired_blocks_ = 0;
    echo_frames_ = 0;
    reference_frames_ = 0;
    max_process_us_ = 0;
    active_.store(true, std::memory_order_release);
    ESP_LOGI(kTag, "AEC/VAD start: frame=%u vad=%u ms internal before=%zu free=%zu largest=%zu",
             kAecSamples, kVadFrameMs, free_before,
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return true;
}

void HiYaKaBargeIn::Stop() {
    std::lock_guard lock(mutex_);
    active_.store(false, std::memory_order_release);
    if (aec_ == nullptr)
        return;
    vad_destroy(vad_);
    vad_ = nullptr;
    aec_destroy(aec_);
    aec_ = nullptr;
    speech_history_.reset();
    ESP_LOGI(kTag, "AEC/VAD stop: frames=%u speaker-ref=%u echo-veto=%u unpaired=%u aec max=%lu us",
             processed_frames_, reference_frames_, echo_frames_, unpaired_blocks_,
             static_cast<unsigned long>(max_process_us_));
}

bool IRAM_ATTR HiYaKaBargeIn::OnReceive(i2s_chan_handle_t, i2s_event_data_t* event, void* context) {
    auto& self = *static_cast<HiYaKaBargeIn*>(context);
    if (self.active_.load(std::memory_order_acquire))
        Push(self.rx_, *event, false);
    return false;
}

bool IRAM_ATTR HiYaKaBargeIn::OnSent(i2s_chan_handle_t, i2s_event_data_t* event, void* context) {
    auto& self = *static_cast<HiYaKaBargeIn*>(context);
    if (self.active_.load(std::memory_order_acquire))
        Push(self.tx_, *event, true);
    return false;
}

void IRAM_ATTR HiYaKaBargeIn::Push(Capture& capture, const i2s_event_data_t& event, bool transmit) {
    constexpr size_t kMonoBytes = kDmaSamples * sizeof(int16_t);
    if (event.dma_buf == nullptr || (event.size != kMonoBytes && event.size != 2 * kMonoBytes))
        return;
    const auto write = capture.write.load(std::memory_order_relaxed);
    if (write - capture.read.load(std::memory_order_acquire) >= kBlocks)
        return;

    auto& block = capture.blocks[write % kBlocks];
    block.end_us = static_cast<uint32_t>(esp_timer_get_time());
    const auto* pcm = static_cast<const int16_t*>(event.dma_buf);
    const unsigned stride = event.size == kMonoBytes ? 1 : 2;
    for (unsigned i = 0; i < kDmaSamples; ++i) {
        const auto first = pcm[i * stride];
        block.samples[i] = transmit && stride == 2
                               ? (static_cast<int32_t>(first) + pcm[i * stride + 1]) / 2
                               : first;
    }
    capture.write.store(write + 1, std::memory_order_release);
}

const HiYaKaBargeIn::Block* HiYaKaBargeIn::Front(Capture& capture) {
    const auto read = capture.read.load(std::memory_order_relaxed);
    return read == capture.write.load(std::memory_order_acquire) ? nullptr
                                                                 : &capture.blocks[read % kBlocks];
}

void HiYaKaBargeIn::Pop(Capture& capture) {
    capture.read.store(capture.read.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

void HiYaKaBargeIn::ResetSpeechEvidence() {
    warmup_frames_ = kWarmupFrames;
    vad_samples_ = 0;
    speech_frames_ = 0;
    vad_frame_eligible_ = true;
    history_next_ = 0;
    history_count_ = 0;
    std::fill_n(reference_history_, kAecSamples, 0);
}

HiYaKaBargeIn::SpeechEvidence HiYaKaBargeIn::ClassifySpeechFrame() {
    // Average four samples before correlation to reduce the effect of different
    // speaker and microphone high-frequency responses. Keep the PCM itself intact.
    constexpr unsigned kStride = 4;
    constexpr int kScale = 256;
    constexpr unsigned kBins = kAecSamples / kStride;
    constexpr int kMinimumResidualPower = kBins * 2;
    auto sample_bin = [](const int16_t* samples) {
        return (static_cast<int>(samples[0]) + samples[1] + samples[2] + samples[3]) / kScale;
    };
    int64_t microphone_power = 0;
    int64_t residual_power = 0;
    const auto* current_reference = reference_history_ + kAecSamples;
    int64_t current_reference_power = 0;
    for (unsigned index = 0; index < kAecSamples; index += kStride) {
        const int raw = sample_bin(microphone_ + index);
        const int cleaned = sample_bin(cleaned_ + index);
        const int reference = sample_bin(current_reference + index);
        microphone_power += raw * raw;
        residual_power += cleaned * cleaned;
        current_reference_power += reference * reference;
    }
    last_microphone_power_ = microphone_power;
    last_residual_power_ = residual_power;
    last_reference_power_ = current_reference_power;
    reference_frames_ += current_reference_power >= kBins;
    if (microphone_power < kMinimumResidualPower || residual_power < kMinimumResidualPower) {
        return SpeechEvidence::Quiet;
    }
    // A residual far stronger than the captured microphone frame can be an
    // AEC transient after a speaker syllable. Speech needs raw mic evidence too.
    if (residual_power > 4 * microphone_power) {
        return SpeechEvidence::SpeakerEcho;
    }

    // Check both remaining echo and echo that AEC has already significantly
    // reduced. The latter can still look like speech to WebRTC VAD.
    for (unsigned lag = 0; lag <= kAecSamples; lag += kStride) {
        const auto* ref = current_reference - lag;
        int64_t reference_power = 0;
        int64_t mic_correlation = 0;
        int64_t residual_correlation = 0;
        for (unsigned index = 0; index < kAecSamples; index += kStride) {
            const int reference = sample_bin(ref + index);
            reference_power += reference * reference;
            mic_correlation += reference * sample_bin(microphone_ + index);
            residual_correlation += reference * sample_bin(cleaned_ + index);
        }
        if (reference_power < kBins) {
            continue;
        }
        const bool residual_echo = 100 * residual_correlation * residual_correlation >=
                                   32 * reference_power * residual_power;
        const bool attenuated_echo =
            100 * mic_correlation * mic_correlation >= 48 * reference_power * microphone_power &&
            3 * residual_power <= microphone_power;
        if (residual_echo || attenuated_echo) {
            return SpeechEvidence::SpeakerEcho;
        }
    }
    return SpeechEvidence::NearEnd;
}

bool HiYaKaBargeIn::FeedSpeechDetector(bool eligible) {
    bool detected = false;
    for (unsigned offset = 0; offset < kAecSamples;) {
        const auto count = std::min(kVadSamples - vad_samples_, kAecSamples - offset);
        std::memcpy(vad_frame_ + vad_samples_, cleaned_ + offset, count * sizeof(int16_t));
        vad_frame_eligible_ &= eligible;
        vad_samples_ += count;
        offset += count;
        if (vad_samples_ == kVadSamples) {
            const bool speech =
                vad_process(vad_, vad_frame_, kSampleRate, kVadFrameMs) == VAD_SPEECH;
            speech_frames_ = vad_frame_eligible_ && speech ? speech_frames_ + 1 : 0;
            detected |= speech_frames_ >= kRequiredSpeechFrames;
            vad_samples_ = 0;
            vad_frame_eligible_ = true;
        }
    }
    return detected;
}

void HiYaKaBargeIn::AppendSpeechHistory(bool keep_audio) {
    for (unsigned offset = 0; offset < kAecSamples;) {
        const auto count = std::min(kHistorySamples - history_next_, kAecSamples - offset);
        auto* destination = speech_history_.get() + history_next_;
        if (keep_audio)
            std::memcpy(destination, cleaned_ + offset, count * sizeof(int16_t));
        else
            std::fill_n(destination, count, 0);
        history_next_ = (history_next_ + count) % kHistorySamples;
        offset += count;
    }
    history_count_ = std::min(history_count_ + kAecSamples, kHistorySamples);
}

bool HiYaKaBargeIn::DetectPlaybackSpeech(std::vector<int16_t>& data) {
    constexpr int kFramePeriodUs = AUDIO_CODEC_DMA_FRAME_NUM * 1000000 / kSampleRate;
    // A slightly leading reference preserves a causal echo path for the filter
    // regardless of the phase of the independent DMA completion interrupts.
    constexpr int kEarlyReferenceSlackUs = kFramePeriodUs / 10;
    std::lock_guard lock(mutex_);
    if (aec_ == nullptr)
        return false;

    for (unsigned attempt = 0; attempt < 2 * kBlocks; ++attempt) {
        const auto* rx = Front(rx_);
        const auto* tx = Front(tx_);
        if (rx == nullptr || tx == nullptr)
            return false;

        if (block_offset_ == 0) {
            const auto rx_period = rx->end_us - last_rx_end_;
            const auto tx_period = tx->end_us - last_tx_end_;
            const bool contiguous = previous_pair_ && rx_period >= kFramePeriodUs / 2 &&
                                    rx_period < 3 * kFramePeriodUs / 2 &&
                                    tx_period >= kFramePeriodUs / 2 &&
                                    tx_period < 3 * kFramePeriodUs / 2;
            if (!contiguous) {
                const auto offset = static_cast<int32_t>(tx->end_us - rx->end_us);
                const bool tx_early = offset < -kEarlyReferenceSlackUs;
                const bool rx_early = offset >= kFramePeriodUs - kEarlyReferenceSlackUs;
                if (tx_early || rx_early) {
                    Pop(tx_early ? tx_ : rx_);
                    ++unpaired_blocks_;
                    frame_samples_ = 0;
                    ResetSpeechEvidence();
                    previous_pair_ = false;
                    continue;
                }
            }
            if (previous_pair_ && !contiguous) {
                frame_samples_ = 0;
                ResetSpeechEvidence();
                ++unpaired_blocks_;
            }
            previous_pair_ = true;
            last_rx_end_ = rx->end_us;
            last_tx_end_ = tx->end_us;
        }

        const auto samples = std::min(kDmaSamples - block_offset_, kAecSamples - frame_samples_);
        std::memcpy(microphone_ + frame_samples_, rx->samples + block_offset_,
                    samples * sizeof(int16_t));
        auto* reference = reference_history_ + kAecSamples;
        std::memcpy(reference + frame_samples_, tx->samples + block_offset_,
                    samples * sizeof(int16_t));
        block_offset_ += samples;
        frame_samples_ += samples;
        if (block_offset_ == kDmaSamples) {
            block_offset_ = 0;
            Pop(rx_);
            Pop(tx_);
        }
        if (frame_samples_ < kAecSamples)
            continue;

        frame_samples_ = 0;
        const auto started = esp_timer_get_time();
        aec_process(aec_, microphone_, reference, cleaned_);
        max_process_us_ =
            std::max(max_process_us_, static_cast<uint32_t>(esp_timer_get_time() - started));
        ++processed_frames_;
        // The lag search spans the previous and current reference frames.
        const auto evidence = speech_detected_ ? SpeechEvidence::Quiet : ClassifySpeechFrame();
        std::memcpy(reference_history_, reference, sizeof(cleaned_));
        if (speech_detected_) {
            data.assign(cleaned_, cleaned_ + kAecSamples);
            return true;
        }
        const bool echo = evidence == SpeechEvidence::SpeakerEcho;
        echo_frames_ += echo;
        AppendSpeechHistory(!echo);
        const bool ready = warmup_frames_ == 0;
        if (!ready)
            --warmup_frames_;
        if (!FeedSpeechDetector(ready && evidence == SpeechEvidence::NearEnd))
            return false;

        speech_detected_ = true;
        const unsigned start = (history_next_ + kHistorySamples - history_count_) % kHistorySamples;
        const auto first = std::min(history_count_, kHistorySamples - start);
        data.resize(history_count_);
        std::memcpy(data.data(), speech_history_.get() + start, first * sizeof(int16_t));
        std::memcpy(data.data() + first, speech_history_.get(),
                    (history_count_ - first) * sizeof(int16_t));
        ESP_LOGI(kTag,
                 "Near-end speech confirmed: pre-roll=%u samples, "
                 "speaker-ref=%u echo-veto=%u power=%lu/%lu/%lu",
                 history_count_, reference_frames_, echo_frames_,
                 static_cast<unsigned long>(last_reference_power_),
                 static_cast<unsigned long>(last_microphone_power_),
                 static_cast<unsigned long>(last_residual_power_));
        return true;
    }
    return false;
}

#endif
