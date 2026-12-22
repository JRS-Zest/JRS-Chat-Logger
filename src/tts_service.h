#pragma once
#include <windows.h>
#include <sapi.h>

#include "chat_packet_processor.h"
#include "voicevox_monitor.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

// SAPI 5 (SpVoice) / VOICEVOX によるチャット読み上げ。
// SAPI は Haruka を優先し、VOICEVOX が使えない場合は SAPI へフォールバックする。
class TtsService {
public:
    enum class Engine {
        Sapi,
        VoiceVox,
    };
    using VoiceVoxState = VoiceVoxMonitor::State;

    TtsService() = default;
    ~TtsService();

    void Start();
    void Shutdown();

    void SetEnabled(bool enabled);
    bool IsEnabled() const { return enabled_.load(); }

    void SetEngine(Engine engine) { engine_ = engine; }
    Engine GetEngine() const { return engine_.load(); }
    void SetVoiceVoxConfig(const std::wstring& url, int speakerId);
    void SetSelfName(const std::wstring& name);

    void SetVoiceVoxStateCallback(std::function<void(VoiceVoxState)> cb);
    void RequestVoiceVoxCheck();
    bool CheckVoiceVoxNow(const std::wstring& url, std::wstring& version,
                          std::vector<VoiceVoxStyle>& styles, std::wstring& error);
    std::vector<VoiceVoxStyle> GetVoiceVoxSpeakers() const;

    void SetSelectedTypes(const std::set<ChatType>& types);
    void Enqueue(const ChatMessage& msg);
    void ClearQueue();

private:
    void WorkerLoop();
    void SpeakSapi(ISpVoice* voice, const std::wstring& text);
    void SpeakVoiceVoxOrFallback(ISpVoice* voice, const ChatMessage& msg);
    int ResolveSpeakerForName(const std::wstring& name, int defaultSpeaker);
    static std::wstring BuildText(const ChatMessage& msg);

    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<ChatMessage> queue_;
    std::set<ChatType> selectedTypes_;

    std::atomic<bool> enabled_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> purge_{false};
    std::atomic<Engine> engine_{Engine::Sapi};

    // mutex_ で保護する。
    std::wstring voicevoxUrl_ = L"http://127.0.0.1:50021";
    int voicevoxSpeaker_ = 3;
    std::wstring selfName_;
    std::atomic<uint64_t> voicevoxConfigVersion_{0};

    VoiceVoxMonitor monitor_;

    // ワーカースレッドだけが触る名前読み上げキャッシュと、セッション内の声割り当て。
    std::map<std::wstring, std::vector<uint8_t>> nameWavCache_;
    std::map<std::wstring, int> speakerForName_;
    std::mt19937 rng_{std::random_device{}()};
    uint64_t workerConfigVersion_ = 0;
};
