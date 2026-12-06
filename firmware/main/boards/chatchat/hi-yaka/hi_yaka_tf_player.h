#pragma once

#include "sdkconfig.h"

#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

class HiYaKaTfPlayer {
public:
    enum class State { Idle, Playing, Paused, Finished, Failed };
    bool Start(const std::string& path);
    bool StartDemo();
    bool StartRecording(const std::string& path);
    void TogglePause();
    void Stop();
    bool active() const { return active_; }
    State state() const { return state_; }
    uint32_t elapsed_ms() const { return elapsed_ms_; }
    // WAV duration is known after its header; Ogg duration is known at EOF.
    uint32_t duration_ms() const { return duration_ms_; }
    int progress() const;

private:
    enum class Source { Ogg, Demo, Recording };
    bool StartSource(Source source, const std::string& path);
    void Play();
    State StreamTrack();
    bool QueueRecording(FILE* file);
    bool UpdatePlaybackPosition();
    State WaitForPlaybackEnd();

    std::string path_;
    Source source_ = Source::Ogg;
    uint32_t playback_id_ = 0;
    std::atomic<bool> active_{false};
    std::atomic<bool> stop_{false};
    std::atomic<State> state_{State::Idle};
    std::atomic<uint32_t> elapsed_ms_{0};
    std::atomic<uint32_t> duration_ms_{0};
    bool restore_wake_ = false;
};
#endif
