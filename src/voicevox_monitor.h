#pragma once

#include "voicevox_client.h"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// VOICEVOXエンジンの起動確認と話者一覧キャッシュを管理する。
// ポート確認だけを軽量に行い、開いている場合だけHTTPで /version と /speakers を確認する。
class VoiceVoxMonitor {
public:
    enum class State {
        Unknown,
        Checking,
        Available,
        Unavailable,
    };

    using StateCallback = std::function<void(State)>;

    VoiceVoxMonitor() = default;
    ~VoiceVoxMonitor();

    VoiceVoxMonitor(const VoiceVoxMonitor&) = delete;
    VoiceVoxMonitor& operator=(const VoiceVoxMonitor&) = delete;

    void Start();
    void Stop();

    void SetUrl(const std::wstring& url);
    void RequestCheck();
    bool CheckNow(const std::wstring& url, std::wstring& version,
                  std::vector<VoiceVoxStyle>& styles, std::wstring& error);
    void MarkUnavailable(const std::wstring& error);

    State GetState() const;
    bool IsAvailable() const;
    std::wstring GetLastError() const;
    std::vector<VoiceVoxStyle> GetSpeakers() const;

    void SetStateCallback(StateCallback cb);

private:
    void ThreadLoop();
    void RunCheck(const std::wstring& url, uint64_t generation);
    void NotifyState(State state) const;
    void SetFailureIfCurrent(const std::wstring& url, const std::wstring& error);

    mutable std::mutex mutex_;
    std::mutex checkMutex_;
    std::condition_variable cv_;
    std::thread thread_;
    bool running_ = false;
    bool checkRequested_ = false;

    std::wstring url_ = L"http://127.0.0.1:50021";
    uint64_t generation_ = 0;
    State state_ = State::Unknown;
    std::wstring lastError_;
    std::vector<VoiceVoxStyle> speakers_;
    StateCallback callback_;
};
