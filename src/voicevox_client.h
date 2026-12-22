#pragma once

#include <cstdint>
#include <string>
#include <vector>

// VOICEVOX ローカルHTTP API クライアント。
// エンジン本体や音声モデルは同梱せず、起動中の VOICEVOX にのみ接続する。

struct VoiceVoxStyle {
    int id = -1;
    std::wstring character;
    std::wstring style;

    std::wstring DisplayName() const {
        if (character.empty()) return style;
        if (style.empty()) return character;
        return character + L"（" + style + L"）";
    }
};

// 接続前の軽量確認。指定URLのTCPポートが開いているかだけを見る。
bool VoiceVoxProbePort(const std::wstring& baseUrl, int timeoutMs = 300);

// 接続確認用。成功時は version に /version の文字列を返す。
bool VoiceVoxGetVersion(const std::wstring& baseUrl, std::wstring& version,
                        std::wstring& error, int timeoutMs = 1500);

// /speakers からキャラクター／スタイル一覧を取得する。
bool VoiceVoxGetSpeakers(const std::wstring& baseUrl, std::vector<VoiceVoxStyle>& styles,
                         std::wstring& error, int timeoutMs = 3000);

// /audio_query → /synthesis を実行し、WAVバイト列を返す。
// intonationScale=0 にすると抑揚を平坦化する（名前読み上げ用）。
bool VoiceVoxSynthesize(const std::wstring& baseUrl, int speakerId, const std::wstring& text,
                        std::vector<uint8_t>& wav, std::wstring& error,
                        int timeoutMs = 4000, float intonationScale = 1.0f);
