#include "voicevox_monitor.h"

#include <utility>

VoiceVoxMonitor::~VoiceVoxMonitor() {
    Stop();
}

void VoiceVoxMonitor::Start() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (running_) return;
        running_ = true;
    }
    thread_ = std::thread(&VoiceVoxMonitor::ThreadLoop, this);
}

void VoiceVoxMonitor::Stop() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        running_ = false;
        checkRequested_ = false;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void VoiceVoxMonitor::SetUrl(const std::wstring& url) {
    std::wstring normalized = url.empty() ? L"http://127.0.0.1:50021" : url;
    std::lock_guard<std::mutex> lk(mutex_);
    if (normalized == url_) return;
    url_ = std::move(normalized);
    generation_++;
    state_ = State::Unknown;
    lastError_.clear();
    speakers_.clear();
}

void VoiceVoxMonitor::RequestCheck() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        checkRequested_ = true;
    }
    cv_.notify_one();
}

bool VoiceVoxMonitor::CheckNow(const std::wstring& url, std::wstring& version,
                               std::vector<VoiceVoxStyle>& styles, std::wstring& error) {
    std::lock_guard<std::mutex> checkLock(checkMutex_);

    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        generation = generation_;
    }

    if (!VoiceVoxProbePort(url, 300)) {
        error = L"VOICEVOXが起動していません";
        SetFailureIfCurrent(url, error);
        return false;
    }

    if (!VoiceVoxGetVersion(url, version, error, 1500)) {
        SetFailureIfCurrent(url, error.empty() ? L"VOICEVOXに接続できません" : error);
        return false;
    }

    if (!VoiceVoxGetSpeakers(url, styles, error, 3000)) {
        SetFailureIfCurrent(url, error.empty() ? L"VOICEVOXの話者一覧を取得できません" : error);
        return false;
    }

    StateCallback callback;
    bool stateChanged = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (url == url_ && generation == generation_) {
            if (state_ != State::Available) stateChanged = true;
            state_ = State::Available;
            lastError_.clear();
            speakers_ = styles;
            callback = callback_;
        }
    }
    if (stateChanged && callback) callback(State::Available);
    return true;
}

void VoiceVoxMonitor::MarkUnavailable(const std::wstring& error) {
    StateCallback callback;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (state_ != State::Unavailable) {
            state_ = State::Unavailable;
            changed = true;
        }
        lastError_ = error;
        callback = callback_;
    }
    if (changed && callback) callback(State::Unavailable);
}

VoiceVoxMonitor::State VoiceVoxMonitor::GetState() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return state_;
}

bool VoiceVoxMonitor::IsAvailable() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return state_ == State::Available;
}

std::wstring VoiceVoxMonitor::GetLastError() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return lastError_;
}

std::vector<VoiceVoxStyle> VoiceVoxMonitor::GetSpeakers() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return speakers_;
}

void VoiceVoxMonitor::SetStateCallback(StateCallback cb) {
    std::lock_guard<std::mutex> lk(mutex_);
    callback_ = std::move(cb);
}

void VoiceVoxMonitor::NotifyState(State state) const {
    StateCallback callback;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        callback = callback_;
    }
    if (callback) callback(state);
}

void VoiceVoxMonitor::SetFailureIfCurrent(const std::wstring& url, const std::wstring& error) {
    StateCallback callback;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (url != url_) return;
        if (state_ != State::Unavailable) {
            state_ = State::Unavailable;
            changed = true;
        }
        lastError_ = error;
        callback = callback_;
    }
    if (changed && callback) callback(State::Unavailable);
}

void VoiceVoxMonitor::ThreadLoop() {
    while (true) {
        std::wstring url;
        uint64_t generation = 0;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait(lk, [&]() { return !running_ || checkRequested_; });
            if (!running_) break;
            checkRequested_ = false;
            url = url_;
            generation = generation_;
        }

        {
            std::lock_guard<std::mutex> checkLock(checkMutex_);
            RunCheck(url, generation);
        }
    }
}

void VoiceVoxMonitor::RunCheck(const std::wstring& url, uint64_t generation) {
    StateCallback callback;
    bool stateChanged = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (generation != generation_) return;
        if (state_ != State::Checking) {
            state_ = State::Checking;
            stateChanged = true;
        }
        lastError_.clear();
        callback = callback_;
    }
    if (stateChanged && callback) callback(State::Checking);

    if (!VoiceVoxProbePort(url, 300)) {
        SetFailureIfCurrent(url, L"VOICEVOXが起動していません");
        return;
    }

    std::wstring version;
    std::wstring error;
    if (!VoiceVoxGetVersion(url, version, error, 2000)) {
        SetFailureIfCurrent(url, error.empty() ? L"VOICEVOXに接続できません" : error);
        return;
    }

    std::vector<VoiceVoxStyle> styles;
    if (!VoiceVoxGetSpeakers(url, styles, error, 3000)) {
        SetFailureIfCurrent(url, error.empty() ? L"VOICEVOXの話者一覧を取得できません" : error);
        return;
    }

    callback = nullptr;
    stateChanged = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (generation != generation_) return;
        if (state_ != State::Available) stateChanged = true;
        state_ = State::Available;
        lastError_.clear();
        speakers_ = std::move(styles);
        callback = callback_;
    }
    if (stateChanged && callback) callback(State::Available);
}
