#pragma once
#include "chat_type.h"
#include <string>
#include <vector>
#include <cstdint>
#include <functional>
#include <chrono>

// C# ChatPacketProcessor.cs の完全移植

struct ChatMessage {
    std::chrono::system_clock::time_point timestamp;
    ChatType chatType;
    std::wstring senderName;
    std::wstring message;
};

class ChatPacketProcessor {
public:
    using ChatCallback = std::function<void(const ChatMessage&)>;
    using SelfNameCallback = std::function<void(const std::wstring&)>;

    void SetCallback(ChatCallback cb) { callback_ = std::move(cb); }
    void SetSelfNameCallback(SelfNameCallback cb) { selfNameCallback_ = std::move(cb); }
    void ProcessPacket(const uint8_t* payload, int payloadLen, int dstPort, bool isIncoming);

private:
    void ProcessChatPackets(const uint8_t* payload, int len, bool isIncoming);
    void ProcessWhisperTxPacket(const uint8_t* payload, int len);
    void ProcessServerEncryptTable(const uint8_t* payload, int len);
    void ProcessClientChatSend(const uint8_t* payload, int len);
    void CheckPendingSelfChat(const ChatMessage& msg);

    struct ParseResult {
        std::wstring playerName;
        std::wstring message;
        int consumed;
    };

    bool ParseChatPacket(const uint8_t* data, int dataLen, int cmdIdx, ParseResult& out);
    bool ParseServerAllPacket(const uint8_t* data, int dataLen, int cmdIdx, ParseResult& out);

    static int FindSequence(const uint8_t* data, int dataLen, const uint8_t* seq, int seqLen, int startIdx);
    static int ExtractBitsLsb(const uint8_t* bytes, int byteCount, int startBit, int length);
    bool IsDuplicate(const uint8_t* data, int offset, int len);
    void CleanupCache();

    ChatCallback callback_;
    SelfNameCallback selfNameCallback_;

    // サーバーから送られるクライアント→サーバーパケット暗号用テーブル (93バイト×2)
    static constexpr int ENC_TABLE_SIZE = 93;
    uint8_t encTable_[2][ENC_TABLE_SIZE] = {};
    bool encTableValid_[2] = {};
    int encTableCurrent_ = 0;

    // 自分のチャット送信 (0x1029) とサーバーからのエコーを照合するための保留情報
    bool pendingSelfChat_ = false;
    bool pendingSelfChatExact_ = false;
    ChatType pendingSelfChatType_ = ChatType::General;
    std::wstring pendingSelfChatMessage_;
    int pendingSelfChatBytes_ = 0;
    std::chrono::steady_clock::time_point pendingSelfChatTime_{};

    // 重複チェックキャッシュ
    struct CacheEntry {
        std::vector<uint8_t> data;
        std::chrono::steady_clock::time_point time;
    };
    std::vector<CacheEntry> cache_;
    static constexpr double DUPLICATE_THRESHOLD_SEC = 0.5;
    static constexpr double CLEANUP_THRESHOLD_SEC = 5.0;
};
