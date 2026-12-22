#include "tts_service.h"

#include "voicevox_client.h"

#include <mmsystem.h>

#include <cwchar>
#include <vector>

namespace {
// SAPI の音声一覧から Haruka を優先して選択する。
// 見つからない場合は SpVoice の既定音声をそのまま使う。
void SelectPreferredVoice(ISpVoice* voice) {
    if (!voice) return;

    ISpObjectTokenCategory* category = nullptr;
    if (FAILED(CoCreateInstance(CLSID_SpObjectTokenCategory, nullptr, CLSCTX_ALL,
                                IID_ISpObjectTokenCategory,
                                reinterpret_cast<void**>(&category))) ||
        !category) {
        return;
    }

    IEnumSpObjectTokens* tokens = nullptr;
    if (SUCCEEDED(category->SetId(SPCAT_VOICES, FALSE)) &&
        SUCCEEDED(category->EnumTokens(nullptr, nullptr, &tokens)) && tokens) {
        ISpObjectToken* token = nullptr;
        while (tokens->Next(1, &token, nullptr) == S_OK) {
            LPWSTR description = nullptr;
            bool isHaruka = false;
            if (SUCCEEDED(token->GetStringValue(L"Description", &description)) && description) {
                if (wcsstr(description, L"Haruka")) isHaruka = true;
                CoTaskMemFree(description);
            }
            if (isHaruka) {
                voice->SetVoice(token);
                token->Release();
                break;
            }
            token->Release();
        }
        tokens->Release();
    }
    category->Release();
}
}

TtsService::~TtsService() {
    Shutdown();
}

void TtsService::Start() {
    if (running_.exchange(true)) return;
    monitor_.Start();
    worker_ = std::thread(&TtsService::WorkerLoop, this);
}

void TtsService::Shutdown() {
    running_ = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        queue_.clear();
        purge_ = true;
    }
    PlaySoundW(nullptr, nullptr, 0);
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    monitor_.Stop();
}

void TtsService::SetEnabled(bool enabled) {
    enabled_ = enabled;
    if (!enabled) {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            queue_.clear();
            purge_ = true;
        }
        // VOICEVOX の WAV 再生は PlaySound を使うため、SAPI と違って即時停止できる。
        PlaySoundW(nullptr, nullptr, 0);
    }
    cv_.notify_all();
}

void TtsService::SetVoiceVoxConfig(const std::wstring& url, int speakerId) {
    std::wstring normalized = url.empty() ? L"http://127.0.0.1:50021" : url;
    int normalizedSpeaker = speakerId >= 0 ? speakerId : 3;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        changed = (voicevoxUrl_ != normalized || voicevoxSpeaker_ != normalizedSpeaker);
        if (changed) {
            voicevoxUrl_ = normalized;
            voicevoxSpeaker_ = normalizedSpeaker;
            voicevoxConfigVersion_.fetch_add(1);
        }
    }
    monitor_.SetUrl(normalized);
}

void TtsService::SetSelfName(const std::wstring& name) {
    std::lock_guard<std::mutex> lk(mutex_);
    selfName_ = name;
}

void TtsService::SetVoiceVoxStateCallback(std::function<void(VoiceVoxState)> cb) {
    monitor_.SetStateCallback([cb = std::move(cb)](VoiceVoxMonitor::State state) {
        if (cb) cb(state);
    });
}

void TtsService::RequestVoiceVoxCheck() {
    monitor_.RequestCheck();
}

bool TtsService::CheckVoiceVoxNow(const std::wstring& url, std::wstring& version,
                                  std::vector<VoiceVoxStyle>& styles, std::wstring& error) {
    return monitor_.CheckNow(url, version, styles, error);
}

std::vector<VoiceVoxStyle> TtsService::GetVoiceVoxSpeakers() const {
    return monitor_.GetSpeakers();
}

void TtsService::SetSelectedTypes(const std::set<ChatType>& types) {
    std::lock_guard<std::mutex> lk(mutex_);
    selectedTypes_ = types;
}

void TtsService::ClearQueue() {
    std::lock_guard<std::mutex> lk(mutex_);
    queue_.clear();
}

void TtsService::Enqueue(const ChatMessage& msg) {
    if (!enabled_.load()) return;
    if (msg.message.empty()) return;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (selectedTypes_.count(msg.chatType) == 0) return;
    }

    {
        std::lock_guard<std::mutex> lk(mutex_);
        queue_.push_back(msg);
    }
    cv_.notify_one();
}

std::wstring TtsService::BuildText(const ChatMessage& msg) {
    std::wstring body = msg.message;
    if (body.empty()) return L"";

    if (msg.senderName.empty()) return body;

    // コロンだと「名前を呼びかけてから本文」に聞こえるため、引用符で区切る。
    const std::wstring quoted = L"「" + body + L"」";

    switch (msg.chatType) {
        case ChatType::WhisperRx:
            return msg.senderName + L"から" + quoted;
        case ChatType::WhisperTx:
            return msg.senderName + L"へ" + quoted;
        case ChatType::General:
        case ChatType::Party:
        case ChatType::Guild:
        case ChatType::All:
        case ChatType::ServerAll:
        default:
            return msg.senderName + quoted;
    }
}

void TtsService::SpeakSapi(ISpVoice* voice, const std::wstring& text) {
    if (!voice) return;

    HRESULT sr = voice->Speak(text.c_str(), SPF_ASYNC | SPF_IS_NOT_XML, nullptr);
    if (FAILED(sr)) return;

    // 読み上げ中にOFF/終了されたら即座に中断する。
    while (voice->WaitUntilDone(50) == S_FALSE) {
        if (!running_.load() || !enabled_.load() || purge_.load()) {
            voice->Speak(nullptr, SPF_PURGEBEFORESPEAK, nullptr);
            break;
        }
    }
}

int TtsService::ResolveSpeakerForName(const std::wstring& name, int defaultSpeaker) {
    if (name.empty()) return defaultSpeaker;

    auto it = speakerForName_.find(name);
    if (it != speakerForName_.end()) return it->second;

    const auto styles = monitor_.GetSpeakers();
    std::vector<int> candidates;
    std::set<std::wstring> seenCharacters;
    for (const auto& style : styles) {
        std::wstring characterKey = style.character.empty() ? style.style : style.character;
        if (style.id >= 0 && seenCharacters.insert(characterKey).second) {
            // 各キャラクターの先頭スタイル（通常はノーマル）だけを候補にする。
            candidates.push_back(style.id);
        }
    }
    if (candidates.empty()) return defaultSpeaker;

    std::set<int> used;
    for (const auto& entry : speakerForName_) used.insert(entry.second);

    std::vector<int> unused;
    for (int id : candidates) {
        if (used.count(id) == 0) unused.push_back(id);
    }

    const std::vector<int>& pool = unused.empty() ? candidates : unused;
    std::uniform_int_distribution<size_t> dist(0, pool.size() - 1);
    int selected = pool[dist(rng_)];
    speakerForName_[name] = selected;
    return selected;
}

void TtsService::SpeakVoiceVoxOrFallback(ISpVoice* voice, const ChatMessage& msg) {
    std::wstring url;
    int speakerId = 3;
    std::wstring selfName;
    uint64_t configVersion = 0;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        url = voicevoxUrl_;
        speakerId = voicevoxSpeaker_;
        selfName = selfName_;
        configVersion = voicevoxConfigVersion_.load();
    }

    // URLや話者・自分のキャラ名が変わったら、名前読み上げキャッシュと声割り当てを捨てる。
    if (configVersion != workerConfigVersion_) {
        nameWavCache_.clear();
        speakerForName_.clear();
        workerConfigVersion_ = configVersion;
    }

    const std::wstring& body = msg.message;
    const std::wstring quoted = L"「" + body + L"」";

    std::wstring nameText;
    std::wstring messageText;
    if (msg.senderName.empty()) {
        messageText = body;
    } else {
        messageText = quoted;
        switch (msg.chatType) {
            case ChatType::WhisperRx:
                nameText = msg.senderName + L"から";
                break;
            case ChatType::WhisperTx:
                nameText = msg.senderName + L"へ";
                break;
            default:
                nameText = msg.senderName;
                break;
        }
    }

    auto canPlay = [&]() {
        return running_.load() && enabled_.load() && !purge_.load();
    };

    // VOICEVOXが利用可能と確認できるまでは、HTTPを試さず即SAPI5で読む。
    if (!monitor_.IsAvailable()) {
        if (canPlay()) SpeakSapi(voice, BuildText(msg));
        return;
    }

    // 自分の発言（ログイン時の送信パケットから取得したキャラクター名）とささやき送信は
    // 設定中の話者を使う。それ以外は送信者名ごとにセッション内でランダムな話者を割り当てる。
    if (!msg.senderName.empty() && msg.chatType != ChatType::WhisperTx &&
        (selfName.empty() || msg.senderName != selfName)) {
        speakerId = ResolveSpeakerForName(msg.senderName, speakerId);
    }

    // 名前は抑揚を平坦化した別音声。本文とは別に合成し、1キュー内で続けて再生する。
    std::vector<uint8_t> nameWav;
    std::wstring failureText;
    bool nameReady = nameText.empty();
    if (!nameText.empty()) {
        const std::wstring cacheKey = std::to_wstring(speakerId) + L"|" + nameText;
        auto it = nameWavCache_.find(cacheKey);
        if (it != nameWavCache_.end()) {
            nameWav = it->second;
            nameReady = !nameWav.empty();
        } else {
            std::wstring nameError;
            if (VoiceVoxSynthesize(url, speakerId, nameText, nameWav,
                                   nameError, 4000, 0.0f) && !nameWav.empty()) {
                if (nameWavCache_.size() >= 200) nameWavCache_.clear();
                nameWavCache_[cacheKey] = nameWav;
                nameReady = true;
            } else {
                failureText = nameError;
            }
        }
    }

    std::vector<uint8_t> messageWav;
    std::wstring error;
    bool messageReady = false;
    if (nameReady) {
        messageReady = VoiceVoxSynthesize(url, speakerId, messageText,
                                          messageWav, error, 4000);
        if (!messageReady && failureText.empty()) failureText = error;
    }

    if (!nameReady || !messageReady) {
        if (canPlay()) {
            monitor_.MarkUnavailable(failureText.empty()
                ? L"VOICEVOXとの通信に失敗しました" : failureText);
            SpeakSapi(voice, BuildText(msg));
        }
        return;
    }

    if (!canPlay()) return;

    if (!nameText.empty()) {
        if (!PlaySoundW(reinterpret_cast<LPCWSTR>(nameWav.data()), nullptr,
                        SND_MEMORY | SND_SYNC | SND_NODEFAULT)) {
            if (canPlay()) SpeakSapi(voice, BuildText(msg));
            return;
        }
        if (!canPlay()) return;
    }

    if (!PlaySoundW(reinterpret_cast<LPCWSTR>(messageWav.data()), nullptr,
                    SND_MEMORY | SND_SYNC | SND_NODEFAULT)) {
        if (canPlay()) SpeakSapi(voice, messageText);
    }
}

void TtsService::WorkerLoop() {
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool comInitialized = SUCCEEDED(hrCo);

    ISpVoice* voice = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_ALL, IID_ISpVoice,
                                  reinterpret_cast<void**>(&voice));
    if (FAILED(hr) || !voice) {
        running_ = false;
        if (comInitialized) CoUninitialize();
        return;
    }

    SelectPreferredVoice(voice);
    voice->SetVolume(100);
    voice->SetRate(0);

    while (running_.load()) {
        ChatMessage msg;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait(lk, [&]() {
                return !running_.load() || purge_.load() ||
                       (enabled_.load() && !queue_.empty());
            });

            if (!running_.load()) break;

            if (purge_.exchange(false)) {
                lk.unlock();
                voice->Speak(nullptr, SPF_PURGEBEFORESPEAK, nullptr);
                PlaySoundW(nullptr, nullptr, 0);
                continue;
            }

            if (!enabled_.load()) {
                queue_.clear();
                continue;
            }

            if (queue_.empty()) continue;
            msg = std::move(queue_.front());
            queue_.pop_front();
        }

        if (msg.message.empty() || !running_.load() || !enabled_.load()) continue;

        if (engine_.load() == Engine::VoiceVox) {
            SpeakVoiceVoxOrFallback(voice, msg);
        } else {
            SpeakSapi(voice, BuildText(msg));
        }
    }

    voice->Speak(nullptr, SPF_PURGEBEFORESPEAK, nullptr);
    PlaySoundW(nullptr, nullptr, 0);
    voice->Release();
    if (comInitialized) CoUninitialize();
}
