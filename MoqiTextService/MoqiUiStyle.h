//
//    Copyright (C) 2026
//

#pragma once

#include <windows.h>
#include <ShlObj.h>
#include <json/json.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace Moqi {

enum class UiCornerStyle {
    None = 0,
    Small = 1,
    Round = 2,
};

enum class UiColorMode {
    Auto = 0,
    None = 1,
    Custom = 2,
};

struct UiColorSpec {
    UiColorMode mode = UiColorMode::Auto;
    COLORREF color = RGB(0, 0, 0);

    bool operator==(const UiColorSpec& other) const {
        return mode == other.mode && (mode != UiColorMode::Custom || color == other.color);
    }

    bool operator!=(const UiColorSpec& other) const {
        return !(*this == other);
    }
};

struct CandidateUiStyle {
    UiCornerStyle cornerStyle = UiCornerStyle::Round;
    bool shadow = true;
    UiColorSpec borderColor{UiColorMode::Auto, RGB(66, 66, 72)};
    int borderWidth = 1;
    int highlightRadius = 6;
    UiColorSpec highlightBorder{UiColorMode::Auto, RGB(255, 255, 255)};
    bool showLabelDot = false;
    UiColorSpec labelColor{UiColorMode::Auto, RGB(142, 142, 147)};
    UiColorSpec highlightLabelColor{UiColorMode::Auto, RGB(232, 236, 245)};
    double labelScale = 0.88;
    double fontScale = 1.0;
    bool commentAlignRight = true;
    int paddingX = 7;
    int paddingY = 7;
    int itemPaddingX = 9;
    int itemPaddingY = 4;
    int rowSpacing = 2;
    int labelGap = 8;
    int commentGap = 12;
    int minWidth = 196;
    bool stickyWidth = true;
    int caretGapY = 10;
    int caretGapX = 8;
    bool flipAboveWhenBottomClipped = true;
    bool anchorToCompositionStart = false;
    bool topHighlightSheen = true;

    bool operator==(const CandidateUiStyle& o) const {
        return cornerStyle == o.cornerStyle &&
               shadow == o.shadow &&
               borderColor == o.borderColor &&
               borderWidth == o.borderWidth &&
               highlightRadius == o.highlightRadius &&
               highlightBorder == o.highlightBorder &&
               showLabelDot == o.showLabelDot &&
               labelColor == o.labelColor &&
               highlightLabelColor == o.highlightLabelColor &&
               std::fabs(labelScale - o.labelScale) < 0.001 &&
               std::fabs(fontScale - o.fontScale) < 0.001 &&
               commentAlignRight == o.commentAlignRight &&
               paddingX == o.paddingX &&
               paddingY == o.paddingY &&
               itemPaddingX == o.itemPaddingX &&
               itemPaddingY == o.itemPaddingY &&
               rowSpacing == o.rowSpacing &&
               labelGap == o.labelGap &&
               commentGap == o.commentGap &&
               minWidth == o.minWidth &&
               stickyWidth == o.stickyWidth &&
               caretGapY == o.caretGapY &&
               caretGapX == o.caretGapX &&
               flipAboveWhenBottomClipped == o.flipAboveWhenBottomClipped &&
               anchorToCompositionStart == o.anchorToCompositionStart &&
               topHighlightSheen == o.topHighlightSheen;
    }

    bool operator!=(const CandidateUiStyle& o) const {
        return !(*this == o);
    }
};

namespace UiStyleDetail {

template <typename T>
inline T clampValue(T v, T lo, T hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

inline std::string toLowerTrimmed(std::string s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    std::string out = s.substr(start, end - start);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

inline int hexDigit(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

inline bool parseHexRgb(const std::string& raw, COLORREF& outColor) {
    std::string s = toLowerTrimmed(raw);
    if (!s.empty() && s[0] == '#') {
        s.erase(s.begin());
    }
    if (s.size() != 6) {
        return false;
    }
    int d[6];
    for (int i = 0; i < 6; ++i) {
        d[i] = hexDigit(s[i]);
        if (d[i] < 0) {
            return false;
        }
    }
    const BYTE r = static_cast<BYTE>((d[0] << 4) | d[1]);
    const BYTE g = static_cast<BYTE>((d[2] << 4) | d[3]);
    const BYTE b = static_cast<BYTE>((d[4] << 4) | d[5]);
    outColor = RGB(r, g, b);
    return true;
}

inline bool parseColorSpec(const Json::Value& value, bool allowNone, UiColorSpec& outSpec) {
    if (!value.isString()) {
        return false;
    }
    const std::string s = toLowerTrimmed(value.asString());
    if (s.empty() || s == "auto" || s == "default") {
        outSpec.mode = UiColorMode::Auto;
        return true;
    }
    if (allowNone && (s == "none" || s == "transparent" || s == "off")) {
        outSpec.mode = UiColorMode::None;
        return true;
    }
    COLORREF c = RGB(0, 0, 0);
    if (parseHexRgb(s, c)) {
        outSpec.mode = UiColorMode::Custom;
        outSpec.color = c;
        return true;
    }
    return false;
}

inline void readBool(const Json::Value& root, const char* key, bool& dst) {
    if (root.isMember(key) && root[key].isBool()) {
        dst = root[key].asBool();
    }
}

inline void readInt(const Json::Value& root, const char* key, int lo, int hi, int& dst) {
    if (root.isMember(key) && root[key].isNumeric() && !root[key].isBool()) {
        dst = clampValue(static_cast<int>(std::lround(root[key].asDouble())), lo, hi);
    }
}

inline void readDouble(const Json::Value& root, const char* key, double lo, double hi, double& dst) {
    if (root.isMember(key) && root[key].isNumeric() && !root[key].isBool()) {
        const double v = root[key].asDouble();
        if (std::isfinite(v)) {
            dst = clampValue(v, lo, hi);
        }
    }
}

inline std::wstring resolveUiStyleFilePath() {
    wchar_t appData[MAX_PATH] = {};
    DWORD len = ::GetEnvironmentVariableW(L"APPDATA", appData, _countof(appData));
    if (len == 0 || len >= _countof(appData)) {
        if (FAILED(::SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appData))) {
            return L"";
        }
    }
    std::wstring path(appData);
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/') {
        path.push_back(L'\\');
    }
    path += L"Moqi\\ui_style.json";
    return path;
}

inline bool parseUiStyleFile(const std::wstring& path, CandidateUiStyle& outStyle) noexcept {
    try {
        std::ifstream stream(std::filesystem::path(path), std::ios::binary);
        if (!stream.is_open()) {
            return false;
        }
        Json::CharReaderBuilder builder;
        builder["collectComments"] = false;
        Json::Value root;
        std::string errors;
        if (!Json::parseFromStream(builder, stream, &root, &errors) || !root.isObject()) {
            return false;
        }

        CandidateUiStyle style;
        if (root.isMember("corner_style") && root["corner_style"].isString()) {
            const std::string cs = toLowerTrimmed(root["corner_style"].asString());
            if (cs == "none" || cs == "square" || cs == "sharp") {
                style.cornerStyle = UiCornerStyle::None;
            } else if (cs == "small" || cs == "compact") {
                style.cornerStyle = UiCornerStyle::Small;
            } else if (cs == "round" || cs == "macos" || cs == "default") {
                style.cornerStyle = UiCornerStyle::Round;
            }
        }
        readBool(root, "shadow", style.shadow);
        if (root.isMember("border_color")) {
            parseColorSpec(root["border_color"], true, style.borderColor);
        }
        readInt(root, "border_width", 0, 4, style.borderWidth);
        readInt(root, "highlight_radius", 0, 20, style.highlightRadius);
        if (root.isMember("highlight_border")) {
            parseColorSpec(root["highlight_border"], true, style.highlightBorder);
        }
        readBool(root, "show_label_dot", style.showLabelDot);
        if (root.isMember("label_color")) {
            parseColorSpec(root["label_color"], false, style.labelColor);
        }
        if (root.isMember("highlight_label_color")) {
            parseColorSpec(root["highlight_label_color"], false, style.highlightLabelColor);
        }
        readDouble(root, "label_scale", 0.60, 1.15, style.labelScale);
        readDouble(root, "font_scale", 0.50, 2.00, style.fontScale);
        readBool(root, "comment_align_right", style.commentAlignRight);
        readInt(root, "padding_x", 0, 32, style.paddingX);
        readInt(root, "padding_y", 0, 32, style.paddingY);
        readInt(root, "item_padding_x", 0, 32, style.itemPaddingX);
        readInt(root, "item_padding_y", 0, 24, style.itemPaddingY);
        readInt(root, "row_spacing", 0, 24, style.rowSpacing);
        readInt(root, "label_gap", 0, 32, style.labelGap);
        readInt(root, "comment_gap", 0, 48, style.commentGap);
        readInt(root, "min_width", 60, 640, style.minWidth);
        readBool(root, "sticky_width", style.stickyWidth);
        readInt(root, "caret_gap_y", 0, 64, style.caretGapY);
        readInt(root, "caret_gap_x", 0, 64, style.caretGapX);
        readBool(root, "flip_above_when_bottom_clipped", style.flipAboveWhenBottomClipped);
        readBool(root, "anchor_to_composition_start", style.anchorToCompositionStart);
        readBool(root, "top_highlight_sheen", style.topHighlightSheen);

        outStyle = style;
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace UiStyleDetail

class CandidateUiStyleLoader {
public:
    bool reloadIfChanged(bool force = false) noexcept {
        const ULONGLONG now = ::GetTickCount64();
        if (!force && initialized_ && (now - lastCheckTick_) < kStatIntervalMs) {
            return false;
        }
        lastCheckTick_ = now;
        initialized_ = true;

        if (configPath_.empty()) {
            configPath_ = UiStyleDetail::resolveUiStyleFilePath();
        }
        if (configPath_.empty()) {
            return false;
        }

        WIN32_FILE_ATTRIBUTE_DATA attr{};
        if (!::GetFileAttributesExW(configPath_.c_str(), GetFileExInfoStandard, &attr)) {
            if (hasFile_) {
                hasFile_ = false;
                lastWriteTime_ = {};
                lastSizeLow_ = 0;
                lastSizeHigh_ = 0;
                CandidateUiStyle defaults;
                if (current_ != defaults) {
                    current_ = defaults;
                    return true;
                }
            }
            return false;
        }

        const bool sameMeta =
            hasFile_ &&
            attr.ftLastWriteTime.dwLowDateTime == lastWriteTime_.dwLowDateTime &&
            attr.ftLastWriteTime.dwHighDateTime == lastWriteTime_.dwHighDateTime &&
            attr.nFileSizeLow == lastSizeLow_ &&
            attr.nFileSizeHigh == lastSizeHigh_;
        if (!force && sameMeta) {
            return false;
        }

        hasFile_ = true;
        lastWriteTime_ = attr.ftLastWriteTime;
        lastSizeLow_ = attr.nFileSizeLow;
        lastSizeHigh_ = attr.nFileSizeHigh;

        CandidateUiStyle parsed;
        if (!UiStyleDetail::parseUiStyleFile(configPath_, parsed)) {
            return false;
        }
        if (parsed != current_) {
            current_ = parsed;
            return true;
        }
        return false;
    }

    const CandidateUiStyle& current() const {
        return current_;
    }

private:
    static constexpr ULONGLONG kStatIntervalMs = 250;

    std::wstring configPath_;
    CandidateUiStyle current_{};
    bool initialized_ = false;
    bool hasFile_ = false;
    FILETIME lastWriteTime_{};
    DWORD lastSizeLow_ = 0;
    DWORD lastSizeHigh_ = 0;
    ULONGLONG lastCheckTick_ = 0;
};

} // namespace Moqi
