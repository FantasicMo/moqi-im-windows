//
//    Copyright (C) 2026
//

#include "MoqiCandidateWindow.h"
#include "MoqiTextService.h"

#include <LibIME2/src/DebugLogConfig.h>
#include <LibIME2/src/DebugLogFile.h>
#include <LibIME2/src/DrawUtils.h>
#include <LibIME2/src/EditSession.h>
#include <LibIME2/src/TextService.h>
#include <windowsx.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace {

constexpr COLORREF kWindowBackground = RGB(255, 255, 255);
constexpr COLORREF kItemText = RGB(0, 0, 0);
constexpr COLORREF kSelectedBackground = RGB(198, 221, 249);
constexpr COLORREF kSelectedText = RGB(0, 0, 0);
constexpr int kDefaultCandidateSpacing = 12;

// Dynamic DWM API constants (safe regardless of _WIN32_WINNT macro level)
constexpr DWORD kDwmwaTransitionsForceDisabled = 3;
constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
constexpr DWORD kDwmwaWindowCornerPreference = 33;
constexpr DWORD kDwmwaBorderColor = 34;

constexpr DWORD kDwmwcpDoNotRound = 1;
constexpr DWORD kDwmwcpRound = 2;
constexpr DWORD kDwmwcpRoundSmall = 3;
constexpr DWORD kDwmwaColorNone = 0xFFFFFFFEu;
constexpr UINT kWmDpiChanged = 0x02E0;

struct DwmMargins {
    int cxLeftWidth;
    int cxRightWidth;
    int cyTopHeight;
    int cyBottomHeight;
};

using FnDwmSetWindowAttribute = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
using FnDwmExtendFrameIntoClientArea = HRESULT(WINAPI*)(HWND, const DwmMargins*);
using FnGetDpiForWindow = UINT(WINAPI*)(HWND);

struct DwmApi {
    FnDwmSetWindowAttribute setAttr = nullptr;
    FnDwmExtendFrameIntoClientArea extendFrame = nullptr;

    static const DwmApi& instance() {
        static const DwmApi api = []() {
            DwmApi out;
            HMODULE mod = ::GetModuleHandleW(L"dwmapi.dll");
            if (!mod) {
                mod = ::LoadLibraryW(L"dwmapi.dll");
            }
            if (mod) {
                out.setAttr = reinterpret_cast<FnDwmSetWindowAttribute>(
                    ::GetProcAddress(mod, "DwmSetWindowAttribute"));
                out.extendFrame = reinterpret_cast<FnDwmExtendFrameIntoClientArea>(
                    ::GetProcAddress(mod, "DwmExtendFrameIntoClientArea"));
            }
            return out;
        }();
        return api;
    }
};

UINT queryWindowDpi(HWND hwnd) {
    static const FnGetDpiForWindow fnGetDpiForWindow = []() -> FnGetDpiForWindow {
        HMODULE mod = ::GetModuleHandleW(L"user32.dll");
        return mod ? reinterpret_cast<FnGetDpiForWindow>(::GetProcAddress(mod, "GetDpiForWindow")) : nullptr;
    }();
    if (fnGetDpiForWindow && hwnd) {
        const UINT dpi = fnGetDpiForWindow(hwnd);
        if (dpi >= 48 && dpi <= 480) {
            return dpi;
        }
    }
    HDC hdc = ::GetDC(hwnd);
    UINT dpi = 96;
    if (hdc) {
        const int cap = ::GetDeviceCaps(hdc, LOGPIXELSX);
        if (cap >= 48 && cap <= 480) {
            dpi = static_cast<UINT>(cap);
        }
        ::ReleaseDC(hwnd, hdc);
    }
    return dpi;
}

template <typename T>
inline T clampVal(T v, T lo, T hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

inline double colorLuma(COLORREF c) {
    return 0.299 * GetRValue(c) + 0.587 * GetGValue(c) + 0.114 * GetBValue(c);
}

inline bool isDarkColor(COLORREF c) {
    return colorLuma(c) < 115.0;
}

inline COLORREF blendColor(COLORREF a, COLORREF b, double weightA) {
    const double wa = clampVal(weightA, 0.0, 1.0);
    const double wb = 1.0 - wa;
    const BYTE r = static_cast<BYTE>(clampVal(static_cast<int>(std::lround(GetRValue(a) * wa + GetRValue(b) * wb)), 0, 255));
    const BYTE g = static_cast<BYTE>(clampVal(static_cast<int>(std::lround(GetGValue(a) * wa + GetGValue(b) * wb)), 0, 255));
    const BYTE bl = static_cast<BYTE>(clampVal(static_cast<int>(std::lround(GetBValue(a) * wa + GetBValue(b) * wb)), 0, 255));
    return RGB(r, g, bl);
}

inline int colorManhattanDistance(COLORREF a, COLORREF b) {
    return std::abs(static_cast<int>(GetRValue(a)) - static_cast<int>(GetRValue(b))) +
           std::abs(static_cast<int>(GetGValue(a)) - static_cast<int>(GetGValue(b))) +
           std::abs(static_cast<int>(GetBValue(a)) - static_cast<int>(GetBValue(b)));
}

inline COLORREF resolveAutoBorderColor(COLORREF bg) {
    if (isDarkColor(bg)) {
        return blendColor(RGB(255, 255, 255), bg, 0.13);
    }
    return blendColor(RGB(0, 0, 0), bg, 0.16);
}

inline COLORREF resolveDividerColor(COLORREF bg) {
    if (isDarkColor(bg)) {
        return blendColor(RGB(255, 255, 255), bg, 0.12);
    }
    return RGB(220, 220, 220);
}

inline COLORREF resolveLabelColor(const Moqi::UiColorSpec& spec, COLORREF text, COLORREF bg, bool selected) {
    if (spec.mode == Moqi::UiColorMode::Custom) {
        return spec.color;
    }
    if (selected) {
        return blendColor(text, bg, 0.86);
    }
    return blendColor(text, bg, 0.58);
}

inline uint32_t packBgra(BYTE r, BYTE g, BYTE b, BYTE a = 0xFF) {
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}

inline void blendPixel(uint32_t& dst, BYTE sr, BYTE sg, BYTE sb, float alpha) {
    if (alpha <= 0.001f) {
        return;
    }
    if (alpha >= 0.999f) {
        dst = packBgra(sr, sg, sb, 0xFF);
        return;
    }
    const float inv = 1.0f - alpha;
    const float dr = static_cast<float>((dst >> 16) & 0xFFu);
    const float dg = static_cast<float>((dst >> 8) & 0xFFu);
    const float db = static_cast<float>(dst & 0xFFu);
    const BYTE or_ = static_cast<BYTE>(clampVal(static_cast<int>(sr * alpha + dr * inv + 0.5f), 0, 255));
    const BYTE og = static_cast<BYTE>(clampVal(static_cast<int>(sg * alpha + dg * inv + 0.5f), 0, 255));
    const BYTE ob = static_cast<BYTE>(clampVal(static_cast<int>(sb * alpha + db * inv + 0.5f), 0, 255));
    dst = packBgra(or_, og, ob, 0xFF);
}

inline float roundedRectSdf(float px, float py, float cx, float cy, float hx, float hy, float r) {
    const float qx = std::fabs(px - cx) - (hx - r);
    const float qy = std::fabs(py - cy) - (hy - r);
    const float ox = (qx > 0.0f) ? qx : 0.0f;
    const float oy = (qy > 0.0f) ? qy : 0.0f;
    const float inside = (qx > qy) ? qx : qy;
    return std::sqrt(ox * ox + oy * oy) + ((inside < 0.0f) ? inside : 0.0f) - r;
}

void drawRoundedRectAA(
    uint32_t* pixels,
    int bufW,
    int bufH,
    const RECT& rc,
    float radius,
    bool drawFill,
    COLORREF fillColor,
    float fillAlpha,
    float strokeWidth,
    COLORREF strokeColor,
    float strokeAlpha) {
    if (!pixels || bufW <= 0 || bufH <= 0 || rc.right <= rc.left || rc.bottom <= rc.top) {
        return;
    }

    const float x0 = static_cast<float>(rc.left);
    const float y0 = static_cast<float>(rc.top);
    const float x1 = static_cast<float>(rc.right);
    const float y1 = static_cast<float>(rc.bottom);
    const float hx = (x1 - x0) * 0.5f;
    const float hy = (y1 - y0) * 0.5f;
    const float cx = x0 + hx;
    const float cy = y0 + hy;
    const float r = clampVal(radius, 0.0f, (std::min)(hx, hy));

    const int minX = clampVal(static_cast<int>(std::floor(x0)) - 1, 0, bufW - 1);
    const int maxX = clampVal(static_cast<int>(std::ceil(x1)) + 1, 0, bufW - 1);
    const int minY = clampVal(static_cast<int>(std::floor(y0)) - 1, 0, bufH - 1);
    const int maxY = clampVal(static_cast<int>(std::ceil(y1)) + 1, 0, bufH - 1);

    const BYTE fr = GetRValue(fillColor);
    const BYTE fg = GetGValue(fillColor);
    const BYTE fb = GetBValue(fillColor);
    const BYTE sr = GetRValue(strokeColor);
    const BYTE sg = GetGValue(strokeColor);
    const BYTE sb = GetBValue(strokeColor);
    const bool hasStroke = (strokeWidth > 0.05f && strokeAlpha > 0.001f);
    const float strokeInset = hasStroke ? (strokeWidth + 1.0f) : 1.0f;
    const float flatHalfH = hy - (std::max)(r, strokeInset) - 1.0f;
    const bool canFastFill = drawFill && fillAlpha >= 0.999f && flatHalfH > 0.0f;
    const uint32_t fillPacked = packBgra(fr, fg, fb, 0xFF);
    const int fastInnerL = (std::max)(minX, static_cast<int>(std::ceil(x0 + strokeInset)));
    const int fastInnerR = (std::min)(maxX, static_cast<int>(std::floor(x1 - strokeInset)) - 1);

    auto shadePixel = [&](uint32_t& dst, float px, float py) {
        const float d = roundedRectSdf(px, py, cx, cy, hx, hy, r);
        if (d >= 0.75f) {
            return;
        }
        const float cov = clampVal(0.5f - d, 0.0f, 1.0f);
        if (drawFill && fillAlpha > 0.001f) {
            blendPixel(dst, fr, fg, fb, cov * fillAlpha);
        }
        if (hasStroke) {
            const float innerCov = clampVal(0.5f - (d + strokeWidth), 0.0f, 1.0f);
            const float ring = (std::max)(0.0f, cov - innerCov);
            if (ring > 0.001f) {
                blendPixel(dst, sr, sg, sb, ring * strokeAlpha);
            }
        }
    };

    for (int y = minY; y <= maxY; ++y) {
        uint32_t* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(bufW);
        const float py = static_cast<float>(y) + 0.5f;
        if (canFastFill && fastInnerL <= fastInnerR && std::fabs(py - cy) <= flatHalfH) {
            for (int x = minX; x < fastInnerL; ++x) {
                shadePixel(row[x], static_cast<float>(x) + 0.5f, py);
            }
            std::fill_n(row + fastInnerL, static_cast<size_t>(fastInnerR - fastInnerL + 1), fillPacked);
            for (int x = fastInnerR + 1; x <= maxX; ++x) {
                shadePixel(row[x], static_cast<float>(x) + 0.5f, py);
            }
        } else {
            for (int x = minX; x <= maxX; ++x) {
                shadePixel(row[x], static_cast<float>(x) + 0.5f, py);
            }
        }
    }
}

std::wstring currentProcessPath() {
    std::wstring buffer(MAX_PATH, L'\0');
    DWORD len = ::GetModuleFileNameW(nullptr, &buffer[0], static_cast<DWORD>(buffer.size()));
    if (len == 0) {
        return L"";
    }
    while (len >= buffer.size() - 1) {
        buffer.resize(buffer.size() * 2);
        len = ::GetModuleFileNameW(nullptr, &buffer[0], static_cast<DWORD>(buffer.size()));
        if (len == 0) {
            return L"";
        }
    }
    buffer.resize(len);
    return buffer;
}

std::wstring processBaseName(const std::wstring& imagePath) {
    const size_t pos = imagePath.find_last_of(L"\\/");
    return pos == std::wstring::npos ? imagePath : imagePath.substr(pos + 1);
}

std::wstring timestampNow() {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    wchar_t buffer[64] = {0};
    _snwprintf_s(buffer, _countof(buffer), _TRUNCATE,
        L"%04u-%02u-%02u %02u:%02u:%02u.%03u",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buffer;
}

std::wstring formatCandidateWindowLogLine(const std::wstring& message) {
    const std::wstring exeName = processBaseName(currentProcessPath());
    std::wostringstream line;
    line << L"[" << timestampNow() << L"]"
         << L"[pid=" << ::GetCurrentProcessId() << L"]"
         << L"[tid=" << ::GetCurrentThreadId() << L"]"
         << L"[exe=" << (exeName.empty() ? L"<unknown>" : exeName) << L"] "
         << message;
    return line.str();
}

void appendCandidateWindowLog(const std::wstring& message) {
    if (!Ime::isTraceLoggingEnabled()) {
        return;
    }

    const wchar_t* localAppData = _wgetenv(L"LOCALAPPDATA");
    if (!localAppData || !*localAppData) {
        return;
    }

    std::wstring logDir = std::wstring(localAppData) + L"\\MoqiIM\\Log";
    std::wstring logPath = Ime::DebugLogFile::prepareDailyLogFilePath(
        logDir, L"candidate-window.log");
    if (logPath.empty()) {
        return;
    }

    std::wofstream stream(logPath, std::ios::app);
    if (!stream.is_open()) {
        return;
    }
    stream << formatCandidateWindowLogLine(message) << L"\n";
}

std::wstring hwndToString(HWND hwnd) {
    std::wostringstream stream;
    stream << L"0x" << std::hex << reinterpret_cast<UINT_PTR>(hwnd) << std::dec;
    return stream.str();
}

void logCandidateWindowState(const std::wstring& tag, HWND hwnd) {
    if (!hwnd) {
        appendCandidateWindowLog(tag + L" hwnd=<null>");
        return;
    }

    RECT rect{};
    ::GetWindowRect(hwnd, &rect);
    const DWORD style = static_cast<DWORD>(::GetWindowLongPtr(hwnd, GWL_STYLE));
    const DWORD exStyle = static_cast<DWORD>(::GetWindowLongPtr(hwnd, GWL_EXSTYLE));
    const HWND owner = reinterpret_cast<HWND>(::GetWindowLongPtr(hwnd, GWLP_HWNDPARENT));
    const HWND gwOwner = ::GetWindow(hwnd, GW_OWNER);
    const HWND parent = ::GetParent(hwnd);
    const HWND root = ::GetAncestor(hwnd, GA_ROOT);
    const HWND rootOwner = ::GetAncestor(hwnd, GA_ROOTOWNER);

    std::wostringstream log;
    log << tag
        << L" hwnd=" << hwndToString(hwnd)
        << L" visible=" << (::IsWindowVisible(hwnd) ? L"true" : L"false")
        << L" owner=" << hwndToString(owner)
        << L" gw_owner=" << hwndToString(gwOwner)
        << L" parent=" << hwndToString(parent)
        << L" root=" << hwndToString(root)
        << L" root_owner=" << hwndToString(rootOwner)
        << L" style=0x" << std::hex << style
        << L" exstyle=0x" << exStyle << std::dec
        << L" rect=(" << rect.left << L"," << rect.top << L"," << rect.right << L"," << rect.bottom << L")";
    appendCandidateWindowLog(log.str());
}

HWND normalizeCandidateOwnerWindow(HWND hwnd, bool immersive, const wchar_t* reason) {
    if (hwnd == nullptr) {
        return nullptr;
    }

    const HWND root = ::GetAncestor(hwnd, GA_ROOT);
    const HWND rootOwner = ::GetAncestor(hwnd, GA_ROOTOWNER);
    const HWND normalized = immersive ? hwnd : (root != nullptr ? root : hwnd);

    std::wostringstream log;
    log << L"[normalizeCandidateOwnerWindow] reason=" << reason
        << L" immersive=" << (immersive ? L"true" : L"false")
        << L" raw=" << hwndToString(hwnd)
        << L" root=" << hwndToString(root)
        << L" root_owner=" << hwndToString(rootOwner)
        << L" normalized=" << hwndToString(normalized);
    appendCandidateWindowLog(log.str());
    return normalized;
}

void enforceCandidateWindowTopmost(HWND hwnd, bool showWindow, const wchar_t* reason) {
    if (!hwnd) {
        return;
    }

    UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
    if (showWindow) {
        flags |= SWP_SHOWWINDOW;
    }

    ::SetLastError(0);
    const BOOL ok = ::SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, flags);
    const DWORD error = ok ? 0 : ::GetLastError();

    std::wostringstream log;
    log << L"[enforceCandidateWindowTopmost] reason=" << reason
        << L" hwnd=" << hwndToString(hwnd)
        << L" show=" << (showWindow ? L"true" : L"false")
        << L" ok=" << (ok ? L"true" : L"false");
    if (!ok) {
        log << L" last_error=" << error;
    }
    appendCandidateWindowLog(log.str());
    logCandidateWindowState(L"[CandidateWindow::state]", hwnd);
}

HWND resolveCandidateOwnerWindow(Ime::EditSession* session) {
    HWND hwnd = nullptr;
    const wchar_t* source = L"none";
    if (session != nullptr) {
        if (ITfContext* context = session->context()) {
            ITfContextView* view = nullptr;
            if (SUCCEEDED(context->GetActiveView(&view)) && view != nullptr) {
                view->GetWnd(&hwnd);
                if (hwnd != nullptr) {
                    source = L"context-view";
                }
                view->Release();
            }
        }
    }
    if (hwnd == nullptr) {
        hwnd = ::GetFocus();
        if (hwnd != nullptr) {
            source = L"GetFocus";
        }
    }
    if (hwnd == nullptr) {
        hwnd = ::GetForegroundWindow();
        if (hwnd != nullptr) {
            source = L"GetForegroundWindow";
        }
    }
    std::wostringstream log;
    log << L"[resolveCandidateOwnerWindow] session=" << session
        << L" source=" << source << L" hwnd=" << hwnd;
    appendCandidateWindowLog(log.str());
    return hwnd;
}

} // namespace

namespace Moqi {

CandidateWindow::CandidateWindow(Ime::TextService* service, Ime::EditSession* session)
    : Ime::ImeWindow(service),
      shown_(false),
      selKeyWidth_(0),
      textWidth_(0),
      commentWidth_(0),
      itemHeight_(0),
      candPerRow_(1),
      candSpacing_(kDefaultCandidateSpacing),
      colSpacing_(0),
      rowSpacing_(2),
      padX_(7),
      padY_(7),
      itemPadX_(9),
      itemPadY_(4),
      labelGap_(8),
      commentGap_(12),
      borderWidth_(1),
      borderRadius_(8),
      minWidth_(196),
      preeditHeight_(0),
      preeditGap_(8),
      contentTop_(0),
      backgroundColor_(kWindowBackground),
      highlightColor_(kSelectedBackground),
      textColor_(kItemText),
      highlightTextColor_(kSelectedText),
      commentColor_(kItemText),
      commentHighlightColor_(kSelectedText),
      uiStyle_(),
      dwmCornerSupported_(false),
      dwmActive_(false),
      hasThickFrame_(false),
      dwmStateInitialized_(false),
      cachedDwmDarkMode_(FALSE),
      cachedDwmCornerPref_(0),
      cachedDwmBorderAttr_(0),
      cachedDwmShadow_(false),
      batchDepth_(0),
      effectiveDpi_(0),
      measuredWidth_(0),
      measuredHeight_(0),
      sessionStickyWidth_(0),
      backDc_(nullptr),
      backBmp_(nullptr),
      backOldBmp_(nullptr),
      backPixels_(nullptr),
      backW_(0),
      backH_(0),
      labelFont_(nullptr),
      cachedLabelBaseHeight_(0),
      cachedLabelBaseFace_(),
      cachedLabelScale_(0.0),
      preeditCursor_(0),
      commentFont_(nullptr),
      currentSel_(0),
      pressedSel_(-1),
      draggingWindow_(false),
      trackingMouse_(false),
      useCursor_(false) {
    margin_ = 0;

    const HWND rawOwner = resolveCandidateOwnerWindow(session);
    const HWND owner = normalizeCandidateOwnerWindow(rawOwner, service->isImmersive(), L"ctor");
    create(owner, WS_POPUP | WS_CLIPCHILDREN,
           WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE);

    if (hwnd_) {
        const auto& dwm = DwmApi::instance();
        if (dwm.setAttr) {
            const BOOL disableTransitions = TRUE;
            dwm.setAttr(hwnd_, kDwmwaTransitionsForceDisabled, &disableTransitions, sizeof(disableTransitions));

            const DWORD probePref = kDwmwcpRound;
            if (SUCCEEDED(dwm.setAttr(hwnd_, kDwmwaWindowCornerPreference, &probePref, sizeof(probePref)))) {
                dwmCornerSupported_ = true;
            }
        }
        syncDwmFrame();
    }

    std::wostringstream log;
    log << L"[CandidateWindow::ctor] hwnd=" << hwnd_
        << L" raw_owner=" << rawOwner
        << L" owner=" << owner
        << L" dwm_win11=" << (dwmCornerSupported_ ? L"true" : L"false");
    appendCandidateWindowLog(log.str());
    logCandidateWindowState(L"[CandidateWindow::ctor.state]", hwnd_);
}

CandidateWindow::~CandidateWindow(void) {
    releaseBackBuffer();
    releaseLabelFont();
}

void CandidateWindow::releaseBackBuffer() {
    if (backDc_) {
        if (backOldBmp_) {
            ::SelectObject(backDc_, backOldBmp_);
            backOldBmp_ = nullptr;
        }
        if (backBmp_) {
            ::DeleteObject(backBmp_);
            backBmp_ = nullptr;
        }
        ::DeleteDC(backDc_);
        backDc_ = nullptr;
    } else if (backBmp_) {
        ::DeleteObject(backBmp_);
        backBmp_ = nullptr;
    }
    backPixels_ = nullptr;
    backW_ = 0;
    backH_ = 0;
}

bool CandidateWindow::ensureBackBuffer(HDC refDc, int width, int height) {
    if (width <= 0 || height <= 0) {
        return false;
    }
    if (backDc_ && backBmp_ && backPixels_ && backW_ == width && backH_ == height) {
        return true;
    }
    releaseBackBuffer();

    HDC memdc = ::CreateCompatibleDC(refDc);
    if (!memdc) {
        return false;
    }
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dibBits = nullptr;
    HBITMAP membmp = ::CreateDIBSection(memdc, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    if (!membmp || !dibBits) {
        if (membmp) {
            ::DeleteObject(membmp);
        }
        ::DeleteDC(memdc);
        return false;
    }

    backDc_ = memdc;
    backBmp_ = membmp;
    backOldBmp_ = ::SelectObject(backDc_, backBmp_);
    backPixels_ = static_cast<uint32_t*>(dibBits);
    backW_ = width;
    backH_ = height;
    return true;
}

void CandidateWindow::releaseLabelFont() {
    if (labelFont_) {
        ::DeleteObject(labelFont_);
        labelFont_ = nullptr;
    }
    cachedLabelBaseHeight_ = 0;
    cachedLabelBaseFace_.clear();
    cachedLabelScale_ = 0.0;
}

void CandidateWindow::ensureLabelFont() {
    if (!font_) {
        releaseLabelFont();
        return;
    }
    LOGFONTW lf{};
    if (::GetObjectW(font_, sizeof(lf), &lf) == 0) {
        return;
    }
    const double scale = uiStyle_.labelScale;
    const std::wstring face(lf.lfFaceName);
    if (labelFont_ &&
        cachedLabelBaseHeight_ == lf.lfHeight &&
        cachedLabelBaseFace_ == face &&
        std::fabs(cachedLabelScale_ - scale) < 0.001) {
        return;
    }
    const LONG origHeight = lf.lfHeight;
    releaseLabelFont();
    if (origHeight != 0 && std::fabs(scale - 1.0) >= 0.015) {
        const int sign = origHeight < 0 ? -1 : 1;
        const int mag = (std::max)(8, static_cast<int>(std::lround(std::abs(origHeight) * scale)));
        lf.lfHeight = sign * mag;
        lf.lfWidth = 0;
        labelFont_ = ::CreateFontIndirectW(&lf);
    }
    cachedLabelBaseHeight_ = origHeight;
    cachedLabelBaseFace_ = face;
    cachedLabelScale_ = scale;
}

void CandidateWindow::setEffectiveDpi(int dpi) {
    if (dpi < 48 || dpi > 480) {
        return;
    }
    if (effectiveDpi_ != dpi) {
        effectiveDpi_ = dpi;
        sessionStickyWidth_ = 0;
        if (batchDepth_ == 0) {
            recalculateSize();
            if (isVisible()) {
                ::InvalidateRect(hwnd_, NULL, FALSE);
            }
        }
    }
}

int CandidateWindow::windowDpi() const {
    if (effectiveDpi_ >= 48 && effectiveDpi_ <= 480) {
        return effectiveDpi_;
    }
    return static_cast<int>(queryWindowDpi(hwnd_));
}

int CandidateWindow::scaledPx(int dip) const {
    if (dip <= 0) {
        return 0;
    }
    return ::MulDiv(dip, windowDpi(), 96);
}

int CandidateWindow::frameInset() const {
    if (dwmActive_) {
        return 0;
    }
    if (uiStyle_.borderColor.mode == UiColorMode::None || uiStyle_.borderWidth <= 0) {
        return 0;
    }
    return borderWidth_;
}

std::wstring CandidateWindow::formatSelKey(wchar_t key) const {
    std::wstring label;
    label.push_back(key);
    if (uiStyle_.showLabelDot) {
        label.push_back(L'.');
    }
    return label;
}

void CandidateWindow::syncDwmFrame() {
    if (!hwnd_) {
        return;
    }

    const auto& dwm = DwmApi::instance();
    if (!dwmCornerSupported_ || !dwm.setAttr) {
        dwmActive_ = false;
        applyWindowShape();
        return;
    }

    const bool wasDwmActive = dwmActive_;
    dwmActive_ = true;

    // Clear any legacy Win10 HRGN clip once so DWM renders anti-aliased rounded corners & drop shadow.
    if (!dwmStateInitialized_ || !wasDwmActive) {
        ::SetWindowRgn(hwnd_, nullptr, FALSE);
    }

    const bool wantThickFrame = uiStyle_.shadow || uiStyle_.borderColor.mode != UiColorMode::None;
    const LONG_PTR curStyle = ::GetWindowLongPtrW(hwnd_, GWL_STYLE);
    const LONG_PTR targetStyle = wantThickFrame ? (curStyle | WS_THICKFRAME) : (curStyle & ~WS_THICKFRAME);
    bool frameChanged = false;
    if (targetStyle != curStyle) {
        ::SetWindowLongPtrW(hwnd_, GWL_STYLE, targetStyle);
        frameChanged = true;
    }
    hasThickFrame_ = wantThickFrame;

    const BOOL darkMode = isDarkColor(backgroundColor_) ? TRUE : FALSE;
    if (!dwmStateInitialized_ || cachedDwmDarkMode_ != darkMode) {
        dwm.setAttr(hwnd_, kDwmwaUseImmersiveDarkMode, &darkMode, sizeof(darkMode));
        cachedDwmDarkMode_ = darkMode;
    }

    DWORD cornerPref = kDwmwcpRound;
    switch (uiStyle_.cornerStyle) {
    case UiCornerStyle::None:
        cornerPref = kDwmwcpDoNotRound;
        break;
    case UiCornerStyle::Small:
        cornerPref = kDwmwcpRoundSmall;
        break;
    case UiCornerStyle::Round:
    default:
        cornerPref = kDwmwcpRound;
        break;
    }
    if (!dwmStateInitialized_ || cachedDwmCornerPref_ != cornerPref) {
        dwm.setAttr(hwnd_, kDwmwaWindowCornerPreference, &cornerPref, sizeof(cornerPref));
        cachedDwmCornerPref_ = cornerPref;
    }

    DWORD borderAttr = kDwmwaColorNone;
    if (uiStyle_.borderColor.mode == UiColorMode::None || uiStyle_.borderWidth <= 0) {
        borderAttr = kDwmwaColorNone;
    } else if (uiStyle_.borderColor.mode == UiColorMode::Custom) {
        borderAttr = static_cast<DWORD>(uiStyle_.borderColor.color);
    } else {
        borderAttr = static_cast<DWORD>(resolveAutoBorderColor(backgroundColor_));
    }
    if (!dwmStateInitialized_ || cachedDwmBorderAttr_ != borderAttr) {
        dwm.setAttr(hwnd_, kDwmwaBorderColor, &borderAttr, sizeof(borderAttr));
        cachedDwmBorderAttr_ = borderAttr;
    }

    if (dwm.extendFrame && (!dwmStateInitialized_ || cachedDwmShadow_ != uiStyle_.shadow)) {
        const DwmMargins margins = uiStyle_.shadow ? DwmMargins{1, 1, 1, 1} : DwmMargins{0, 0, 0, 0};
        dwm.extendFrame(hwnd_, &margins);
        cachedDwmShadow_ = uiStyle_.shadow;
    }

    dwmStateInitialized_ = true;

    if (frameChanged) {
        ::SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                       SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

STDMETHODIMP CandidateWindow::GetDescription(BSTR* pbstrDescription) {
    if (!pbstrDescription) {
        return E_INVALIDARG;
    }
    *pbstrDescription = SysAllocString(L"Moqi candidate window");
    return S_OK;
}

STDMETHODIMP CandidateWindow::GetGUID(GUID* pguid) {
    if (!pguid) {
        return E_INVALIDARG;
    }
    *pguid = {0x89671502, 0x43ab, 0x4939, {0x84, 0x6f, 0xe8, 0x30, 0x2b, 0x73, 0x7d, 0x3c}};
    return S_OK;
}

STDMETHODIMP CandidateWindow::Show(BOOL bShow) {
    const bool wantShow = (bShow != FALSE);
    const bool wasShown = (shown_ != FALSE);
    const bool currentlyVisible = hwnd_ && (::IsWindowVisible(hwnd_) != FALSE);
    shown_ = wantShow ? TRUE : FALSE;

    if (wantShow) {
        if (!currentlyVisible) {
            {
                std::wostringstream log;
                log << L"[CandidateWindow::Show] bShow=1 hwnd=" << hwnd_
                    << L" owner=" << reinterpret_cast<HWND>(::GetWindowLongPtr(hwnd_, GWLP_HWNDPARENT))
                    << L" gw_owner=" << ::GetWindow(hwnd_, GW_OWNER);
                appendCandidateWindowLog(log.str());
            }
            enforceCandidateWindowTopmost(hwnd_, true, L"Show(TRUE)");
            if (hwnd_) {
                ::RedrawWindow(hwnd_, nullptr, nullptr,
                               RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
            }
        } else if ((::GetWindowLongPtrW(hwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
            enforceCandidateWindowTopmost(hwnd_, false, L"Show(TRUE).topmost");
        }
    } else {
        sessionStickyWidth_ = 0;
        if (wasShown || currentlyVisible) {
            hide();
            logCandidateWindowState(L"[CandidateWindow::hide.state]", hwnd_);
        }
    }
    return S_OK;
}

STDMETHODIMP CandidateWindow::IsShown(BOOL* pbShow) {
    if (!pbShow) {
        return E_INVALIDARG;
    }
    *pbShow = shown_;
    return S_OK;
}

STDMETHODIMP CandidateWindow::GetUpdatedFlags(DWORD* pdwFlags) {
    if (!pdwFlags) {
        return E_INVALIDARG;
    }
    *pdwFlags = TF_CLUIE_DOCUMENTMGR | TF_CLUIE_COUNT | TF_CLUIE_SELECTION |
                TF_CLUIE_STRING | TF_CLUIE_PAGEINDEX | TF_CLUIE_CURRENTPAGE;
    return S_OK;
}

STDMETHODIMP CandidateWindow::GetDocumentMgr(ITfDocumentMgr** ppdim) {
    if (!textService_ || !textService_->currentContext()) {
        return E_FAIL;
    }
    return textService_->currentContext()->GetDocumentMgr(ppdim);
}

STDMETHODIMP CandidateWindow::GetCount(UINT* puCount) {
    if (!puCount) {
        return E_INVALIDARG;
    }
    *puCount = (std::min<UINT>)(10, static_cast<UINT>(items_.size()));
    return S_OK;
}

STDMETHODIMP CandidateWindow::GetSelection(UINT* puIndex) {
    if (!puIndex) {
        return E_INVALIDARG;
    }
    if (items_.empty() || currentSel_ < 0 || currentSel_ >= static_cast<int>(items_.size())) {
        *puIndex = 0;
        return S_OK;
    }
    *puIndex = static_cast<UINT>(currentSel_);
    return S_OK;
}

STDMETHODIMP CandidateWindow::GetString(UINT uIndex, BSTR* pbstr) {
    if (!pbstr) {
        return E_INVALIDARG;
    }
    if (uIndex >= items_.size()) {
        return E_INVALIDARG;
    }
    *pbstr = SysAllocString(items_[uIndex].combinedText().c_str());
    return S_OK;
}

STDMETHODIMP CandidateWindow::GetPageIndex(UINT* puIndex, UINT uSize, UINT* puPageCnt) {
    if (!puPageCnt) {
        return E_INVALIDARG;
    }
    *puPageCnt = 1;
    if (puIndex) {
        if (uSize < *puPageCnt) {
            return E_INVALIDARG;
        }
        puIndex[0] = 0;
    }
    return S_OK;
}

STDMETHODIMP CandidateWindow::SetPageIndex(UINT* puIndex, UINT uPageCnt) {
    (void)uPageCnt;
    if (!puIndex) {
        return E_INVALIDARG;
    }
    return S_OK;
}

STDMETHODIMP CandidateWindow::GetCurrentPage(UINT* puPage) {
    if (!puPage) {
        return E_INVALIDARG;
    }
    *puPage = 0;
    return S_OK;
}

void CandidateWindow::add(CandidateUiItem item, wchar_t selKey) {
    items_.push_back(std::move(item));
    selKeys_.push_back(selKey);
}

void CandidateWindow::clear() {
    items_.clear();
    selKeys_.clear();
    itemTextWidths_.clear();
    itemCommentWidths_.clear();
    itemWidths_.clear();
    if (::GetCapture() != hwnd_) {
        pressedSel_ = -1;
    }
}

void CandidateWindow::beginBatchUpdate() {
    ++batchDepth_;
}

void CandidateWindow::endBatchUpdate() {
    if (batchDepth_ > 0) {
        --batchDepth_;
    }
}

void CandidateWindow::setCandPerRow(int n) {
    n = (std::max)(1, n);
    if (candPerRow_ != n) {
        candPerRow_ = n;
        sessionStickyWidth_ = 0;
        if (batchDepth_ == 0) {
            recalculateSize();
        }
    }
}

void CandidateWindow::setCandSpacing(int spacing) {
    spacing = (std::max)(0, spacing);
    if (candSpacing_ != spacing) {
        candSpacing_ = spacing;
        sessionStickyWidth_ = 0;
        if (batchDepth_ == 0) {
            recalculateSize();
            if (isVisible()) {
                ::InvalidateRect(hwnd_, NULL, FALSE);
            }
        }
    }
}

void CandidateWindow::setCurrentSel(int sel) {
    if (items_.empty()) {
        currentSel_ = 0;
        return;
    }
    if (sel < 0 || sel >= static_cast<int>(items_.size())) {
        sel = 0;
    }
    if (currentSel_ != sel) {
        currentSel_ = sel;
        if (batchDepth_ == 0 && isVisible()) {
            ::RedrawWindow(hwnd_, nullptr, nullptr,
                           RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        }
    }
}

void CandidateWindow::setUseCursor(bool use) {
    if (useCursor_ != use) {
        useCursor_ = use;
        if (batchDepth_ == 0 && isVisible()) {
            ::InvalidateRect(hwnd_, NULL, FALSE);
        }
    }
}

void CandidateWindow::setPreeditText(std::wstring text) {
    if (preedit_ != text) {
        preedit_ = std::move(text);
        if (preeditCursor_ > static_cast<int>(preedit_.length())) {
            preeditCursor_ = static_cast<int>(preedit_.length());
        }
        if (batchDepth_ == 0) {
            recalculateSize();
            if (isVisible()) {
                ::InvalidateRect(hwnd_, NULL, FALSE);
            }
        }
    }
}

void CandidateWindow::setPreeditCursor(int cursor) {
    cursor = (std::max)(0, (std::min)(cursor, static_cast<int>(preedit_.length())));
    if (preeditCursor_ != cursor) {
        preeditCursor_ = cursor;
        if (batchDepth_ == 0 && isVisible() && !preedit_.empty()) {
            ::InvalidateRect(hwnd_, NULL, FALSE);
        }
    }
}

void CandidateWindow::setCommentFont(HFONT font) {
    if (commentFont_ != font) {
        commentFont_ = font;
        sessionStickyWidth_ = 0;
        if (batchDepth_ == 0) {
            recalculateSize();
            if (isVisible()) {
                ::InvalidateRect(hwnd_, NULL, FALSE);
            }
        }
    }
}

void CandidateWindow::setBackgroundColor(COLORREF color) {
    if (backgroundColor_ != color) {
        backgroundColor_ = color;
        syncDwmFrame();
        if (batchDepth_ == 0 && isVisible()) {
            ::InvalidateRect(hwnd_, NULL, FALSE);
        }
    }
}

void CandidateWindow::setHighlightColor(COLORREF color) {
    if (highlightColor_ != color) {
        highlightColor_ = color;
        if (batchDepth_ == 0 && isVisible()) {
            ::InvalidateRect(hwnd_, NULL, FALSE);
        }
    }
}

void CandidateWindow::setTextColor(COLORREF color) {
    if (textColor_ != color) {
        textColor_ = color;
        if (batchDepth_ == 0 && isVisible()) {
            ::InvalidateRect(hwnd_, NULL, FALSE);
        }
    }
}

void CandidateWindow::setHighlightTextColor(COLORREF color) {
    if (highlightTextColor_ != color) {
        highlightTextColor_ = color;
        if (batchDepth_ == 0 && isVisible()) {
            ::InvalidateRect(hwnd_, NULL, FALSE);
        }
    }
}

void CandidateWindow::setCommentColor(COLORREF color) {
    if (commentColor_ != color) {
        commentColor_ = color;
        if (batchDepth_ == 0 && isVisible()) {
            ::InvalidateRect(hwnd_, NULL, FALSE);
        }
    }
}

void CandidateWindow::setCommentHighlightColor(COLORREF color) {
    if (commentHighlightColor_ != color) {
        commentHighlightColor_ = color;
        if (batchDepth_ == 0 && isVisible()) {
            ::InvalidateRect(hwnd_, NULL, FALSE);
        }
    }
}

void CandidateWindow::setUiStyle(const CandidateUiStyle& style) {
    if (uiStyle_ == style) {
        return;
    }
    uiStyle_ = style;
    sessionStickyWidth_ = 0;
    syncDwmFrame();
    if (batchDepth_ == 0) {
        recalculateSize();
        if (isVisible()) {
            ::InvalidateRect(hwnd_, NULL, FALSE);
        }
    }
}

void CandidateWindow::syncOwner(Ime::EditSession* session) {
    if (!hwnd_) {
        return;
    }

    const HWND rawOwner = resolveCandidateOwnerWindow(session);
    const HWND owner = normalizeCandidateOwnerWindow(rawOwner, textService_->isImmersive(), L"syncOwner");
    if (owner == nullptr) {
        std::wostringstream log;
        log << L"[CandidateWindow::syncOwner] owner unavailable hwnd=" << hwnd_
            << L" current_owner="
            << reinterpret_cast<HWND>(::GetWindowLongPtr(hwnd_, GWLP_HWNDPARENT))
            << L" current_gw_owner=" << ::GetWindow(hwnd_, GW_OWNER)
            << L" raw_owner=" << rawOwner
            << L" shown=" << shown_;
        appendCandidateWindowLog(log.str());
        logCandidateWindowState(L"[CandidateWindow::syncOwner.owner_unavailable.state]", hwnd_);
        return;
    }

    const HWND currentOwner =
        reinterpret_cast<HWND>(::GetWindowLongPtr(hwnd_, GWLP_HWNDPARENT));
    const HWND currentGwOwner = ::GetWindow(hwnd_, GW_OWNER);
    bool ownerUpdated = false;
    DWORD ownerError = 0;
    if (currentOwner != owner) {
        ::SetLastError(0);
        ::SetWindowLongPtr(hwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner));
        ownerError = ::GetLastError();
        ownerUpdated = ownerError == 0;
    }

    if (shown_ && ::IsWindowVisible(hwnd_)) {
        const bool isTopmost = (::GetWindowLongPtrW(hwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        if (ownerUpdated || !isTopmost) {
            enforceCandidateWindowTopmost(hwnd_, false, L"syncOwner");
        }
    }

    std::wostringstream log;
    log << L"[CandidateWindow::syncOwner] hwnd=" << hwnd_
        << L" old_owner=" << currentOwner
        << L" old_gw_owner=" << currentGwOwner
        << L" raw_owner=" << rawOwner
        << L" new_owner=" << owner
        << L" shown=" << shown_
        << L" owner_updated=" << (ownerUpdated ? L"true" : L"false");
    if (ownerError != 0) {
        log << L" last_error=" << ownerError;
    }
    appendCandidateWindowLog(log.str());
    logCandidateWindowState(L"[CandidateWindow::syncOwner.state]", hwnd_);
}

void CandidateWindow::measureLayout() {
    padX_ = scaledPx(uiStyle_.paddingX);
    padY_ = scaledPx(uiStyle_.paddingY);
    itemPadX_ = scaledPx(uiStyle_.itemPaddingX);
    itemPadY_ = scaledPx(uiStyle_.itemPaddingY);
    rowSpacing_ = scaledPx(uiStyle_.rowSpacing);
    colSpacing_ = candPerRow_ > 1 ? scaledPx(candSpacing_) : 0;
    labelGap_ = scaledPx(uiStyle_.labelGap);
    commentGap_ = scaledPx(uiStyle_.commentGap);
    borderWidth_ = (std::max)(0, scaledPx(uiStyle_.borderWidth));
    preeditGap_ = scaledPx(8);
    minWidth_ = candPerRow_ == 1 ? scaledPx(uiStyle_.minWidth) : scaledPx(100);
    switch (uiStyle_.cornerStyle) {
    case UiCornerStyle::None:
        borderRadius_ = 0;
        break;
    case UiCornerStyle::Small:
        borderRadius_ = scaledPx(4);
        break;
    case UiCornerStyle::Round:
    default:
        borderRadius_ = scaledPx(8);
        break;
    }

    if (items_.empty() || currentSel_ < 0 || currentSel_ >= static_cast<int>(items_.size())) {
        currentSel_ = 0;
    }

    const int inset = frameInset();
    if (items_.empty() && preedit_.empty()) {
        selKeyWidth_ = 0;
        textWidth_ = 0;
        commentWidth_ = 0;
        itemHeight_ = 0;
        preeditHeight_ = 0;
        contentTop_ = inset + padY_;
        measuredWidth_ = padX_ * 2 + inset * 2;
        measuredHeight_ = padY_ * 2 + inset * 2;
        sessionStickyWidth_ = 0;
        return;
    }

    ensureLabelFont();

    HDC hdc = ::GetWindowDC(hwnd());
    if (!hdc) {
        return;
    }

    selKeyWidth_ = 0;
    textWidth_ = 0;
    commentWidth_ = 0;
    itemHeight_ = 0;
    preeditHeight_ = 0;
    itemTextWidths_.assign(items_.size(), 0);
    itemCommentWidths_.assign(items_.size(), 0);
    itemWidths_.assign(items_.size(), 0);
    int preeditWidth = 0;

    HFONT effectiveLabelFont = labelFont_ ? labelFont_ : font_;
    HGDIOBJ oldFont = ::SelectObject(hdc, font_);
    TEXTMETRICW metrics = {};
    TEXTMETRICW commentMetrics = {};
    for (int i = 0, n = static_cast<int>(items_.size()); i < n; ++i) {
        SIZE selKeySize = {};
        const std::wstring label = formatSelKey(selKeys_[i]);
        ::SelectObject(hdc, effectiveLabelFont);
        ::GetTextExtentPoint32W(hdc, label.c_str(), static_cast<int>(label.length()), &selKeySize);
        selKeyWidth_ = (std::max)(selKeyWidth_, static_cast<int>(selKeySize.cx));

        SIZE candidateSize = {};
        const CandidateUiItem& item = items_[i];
        ::SelectObject(hdc, font_);
        ::GetTextExtentPoint32W(hdc, item.text.c_str(), static_cast<int>(item.text.length()), &candidateSize);
        itemTextWidths_[i] = static_cast<int>(candidateSize.cx);
        textWidth_ = (std::max)(textWidth_, static_cast<int>(candidateSize.cx));
        int candidateHeight = static_cast<int>(candidateSize.cy);
        if (!item.comment.empty() && commentFont_) {
            SIZE commentSize = {};
            ::SelectObject(hdc, commentFont_);
            ::GetTextExtentPoint32W(hdc, item.comment.c_str(), static_cast<int>(item.comment.length()), &commentSize);
            ::SelectObject(hdc, font_);
            itemCommentWidths_[i] = static_cast<int>(commentSize.cx);
            commentWidth_ = (std::max)(commentWidth_, static_cast<int>(commentSize.cx));
            candidateHeight = (std::max)(candidateHeight, static_cast<int>(commentSize.cy));
        }
        itemHeight_ = (std::max)(itemHeight_, (std::max)(candidateHeight, static_cast<int>(selKeySize.cy)));
    }
    if (!preedit_.empty()) {
        SIZE preeditSize = {};
        ::SelectObject(hdc, font_);
        ::GetTextExtentPoint32W(hdc, preedit_.c_str(), static_cast<int>(preedit_.length()), &preeditSize);
        preeditWidth = static_cast<int>(preeditSize.cx) + itemPadX_ * 2;
        textWidth_ = (std::max)(textWidth_, static_cast<int>(preeditSize.cx));
        preeditHeight_ = static_cast<int>(preeditSize.cy);
    }
    ::SelectObject(hdc, font_);
    ::GetTextMetricsW(hdc, &metrics);
    if (commentFont_) {
        ::SelectObject(hdc, commentFont_);
        ::GetTextMetricsW(hdc, &commentMetrics);
        ::SelectObject(hdc, font_);
    }
    ::SelectObject(hdc, oldFont);
    ::ReleaseDC(hwnd(), hdc);

    const int itemsPerRow = (std::max)(1, candPerRow_);
    int lineHeight = (std::max)(itemHeight_, static_cast<int>(metrics.tmHeight + metrics.tmExternalLeading));
    if (commentFont_) {
        lineHeight = (std::max)(lineHeight, static_cast<int>(commentMetrics.tmHeight + commentMetrics.tmExternalLeading));
    }
    itemHeight_ = lineHeight + itemPadY_ * 2;
    preeditHeight_ = preedit_.empty()
                         ? 0
                         : (std::max)(preeditHeight_, static_cast<int>(metrics.tmHeight + metrics.tmExternalLeading)) + scaledPx(2);

    for (int i = 0, n = static_cast<int>(items_.size()); i < n; ++i) {
        const int commentSectionWidth =
            itemCommentWidths_[i] > 0 ? commentGap_ + itemCommentWidths_[i] : 0;
        itemWidths_[i] = itemPadX_ * 2 + selKeyWidth_ + labelGap_ + itemTextWidths_[i] + commentSectionWidth;
    }

    const int rows = (static_cast<int>(items_.size()) + itemsPerRow - 1) / itemsPerRow;
    int candidateContentWidth = 0;
    for (int row = 0; row < rows; ++row) {
        const int rowStart = row * itemsPerRow;
        const int rowEnd = (std::min)(rowStart + itemsPerRow, static_cast<int>(items_.size()));
        int rowWidth = 0;
        for (int i = rowStart; i < rowEnd; ++i) {
            if (i > rowStart) {
                rowWidth += colSpacing_;
            }
            rowWidth += itemWidth(i);
        }
        candidateContentWidth = (std::max)(candidateContentWidth, rowWidth);
    }
    const int contentWidth = (std::max)(candidateContentWidth, preeditWidth);
    int width = (std::max)(minWidth_, padX_ * 2 + contentWidth) + inset * 2;
    if (uiStyle_.stickyWidth && candPerRow_ == 1 && !items_.empty()) {
        const int shrinkThreshold = scaledPx(120);
        if (width >= sessionStickyWidth_ || (sessionStickyWidth_ - width) > shrinkThreshold) {
            sessionStickyWidth_ = width;
        } else {
            width = sessionStickyWidth_;
        }
    } else {
        sessionStickyWidth_ = 0;
    }

    int contentHeight = rows * itemHeight_ + (std::max)(0, rows - 1) * rowSpacing_;
    if (!preedit_.empty()) {
        contentTop_ = inset + padY_ + preeditHeight_ + preeditGap_;
        contentHeight += preeditHeight_ + preeditGap_;
    } else {
        contentTop_ = inset + padY_;
    }
    const int height = padY_ * 2 + contentHeight + inset * 2;
    measuredWidth_ = width;
    measuredHeight_ = height;

    std::wostringstream log;
    log << L"[CandidateWindow::measureLayout] items=" << items_.size()
        << L" width=" << width << L" height=" << height
        << L" perRow=" << candPerRow_
        << L" dpi=" << windowDpi();
    appendCandidateWindowLog(log.str());
}

void CandidateWindow::recalculateSize() {
    measureLayout();
    if (batchDepth_ > 0 || !hwnd_ || measuredWidth_ <= 0 || measuredHeight_ <= 0) {
        return;
    }
    RECT curRc{};
    ::GetWindowRect(hwnd_, &curRc);
    const int curW = curRc.right - curRc.left;
    const int curH = curRc.bottom - curRc.top;
    if (curW != measuredWidth_ || curH != measuredHeight_) {
        ::SetWindowPos(hwnd_, nullptr, 0, 0, measuredWidth_, measuredHeight_,
                       SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                           SWP_DEFERERASE | SWP_NOCOPYBITS);
        if (!dwmActive_) {
            applyWindowShape(false);
        }
    }
}

void CandidateWindow::moveWindowTo(int x, int y) {
    if (!hwnd_) {
        return;
    }
    RECT curRc{};
    ::GetWindowRect(hwnd_, &curRc);
    if (curRc.left == x && curRc.top == y) {
        return;
    }
    ::SetWindowPos(hwnd_, nullptr, x, y, 0, 0,
                   SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

void CandidateWindow::commitGeometryAndPaint(
    int x, int y, int width, int height, bool showWindow, bool contentDirty) {
    if (!hwnd_ || width <= 0 || height <= 0) {
        return;
    }

    RECT curRc{};
    ::GetWindowRect(hwnd_, &curRc);
    const int curW = curRc.right - curRc.left;
    const int curH = curRc.bottom - curRc.top;
    const bool posChanged = (curRc.left != x || curRc.top != y);
    const bool sizeChanged = (curW != width || curH != height);
    const bool currentlyVisible = (::IsWindowVisible(hwnd_) != FALSE);

    if (!showWindow) {
        if (posChanged || sizeChanged) {
            UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOREDRAW;
            if (!posChanged) flags |= SWP_NOMOVE;
            if (!sizeChanged) flags |= SWP_NOSIZE;
            ::SetWindowPos(hwnd_, nullptr, x, y, width, height, flags);
            if (sizeChanged && !dwmActive_) {
                applyWindowShape(false);
            }
        }
        if (currentlyVisible || shown_) {
            Show(FALSE);
        }
        return;
    }

    shown_ = TRUE;
    if (!currentlyVisible) {
        if (posChanged || sizeChanged) {
            UINT prepFlags = SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOREDRAW;
            if (!posChanged) prepFlags |= SWP_NOMOVE;
            if (!sizeChanged) prepFlags |= SWP_NOSIZE;
            ::SetWindowPos(hwnd_, HWND_TOPMOST, x, y, width, height, prepFlags);
            if (sizeChanged && !dwmActive_) {
                applyWindowShape(false);
            }
        }
        ::SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        ::RedrawWindow(hwnd_, nullptr, nullptr,
                       RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        return;
    }

    const bool isTopmost = (::GetWindowLongPtrW(hwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    if (posChanged || sizeChanged || !isTopmost) {
        UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER;
        if (isTopmost) flags |= SWP_NOZORDER;
        if (!posChanged) flags |= SWP_NOMOVE;
        if (!sizeChanged) flags |= SWP_NOSIZE;
        if (sizeChanged) flags |= (SWP_DEFERERASE | SWP_NOCOPYBITS);
        ::SetWindowPos(hwnd_, HWND_TOPMOST, x, y, width, height, flags);
        if (sizeChanged && !dwmActive_) {
            applyWindowShape(false);
        }
    }

    if (contentDirty || sizeChanged) {
        ::RedrawWindow(hwnd_, nullptr, nullptr,
                       RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
    }
}

LRESULT CandidateWindow::wndProc(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCCALCSIZE:
        if (wp == TRUE && dwmActive_) {
            return 0;
        }
        return ::DefWindowProcW(hwnd_, msg, wp, lp);
    case WM_NCHITTEST:
        return HTCLIENT;
    case WM_NCACTIVATE:
        if (dwmActive_) {
            return TRUE;
        }
        return ::DefWindowProcW(hwnd_, msg, wp, lp);
    case WM_PAINT:
        onPaint();
        return 0;
    case WM_ERASEBKGND:
        return TRUE;
    case WM_LBUTTONDOWN:
        onLButtonDown(wp, lp);
        return 0;
    case WM_MOUSEMOVE:
        onMouseMove(wp, lp);
        return 0;
    case WM_LBUTTONUP:
        onLButtonUp(wp, lp);
        return 0;
    case WM_MOUSELEAVE:
        onMouseLeave();
        return 0;
    case WM_MOUSEWHEEL:
        onMouseWheel(wp, lp);
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case kWmDpiChanged: {
        const int newDpi = static_cast<int>(HIWORD(wp));
        if (newDpi >= 48 && newDpi <= 480) {
            if (auto* textService = static_cast<Moqi::TextService*>(textService_)) {
                textService->onCandidateWindowDpiChanged(newDpi);
            } else {
                setEffectiveDpi(newDpi);
            }
        }
        return 0;
    }
    default:
        return Window::wndProc(msg, wp, lp);
    }
}

void CandidateWindow::onPaint() {
    PAINTSTRUCT ps = {};
    BeginPaint(hwnd_, &ps);
    HDC hdc = ps.hdc;

    RECT rc = {};
    ::GetClientRect(hwnd_, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) {
        EndPaint(hwnd_, &ps);
        return;
    }

    if (!ensureBackBuffer(hdc, w, h)) {
        EndPaint(hwnd_, &ps);
        return;
    }

    HDC memdc = backDc_;
    uint32_t* pixels = backPixels_;
    const size_t pixelCount = static_cast<size_t>(w) * static_cast<size_t>(h);
    const uint32_t bgPacked = packBgra(
        GetRValue(backgroundColor_),
        GetGValue(backgroundColor_),
        GetBValue(backgroundColor_),
        0xFF);
    std::fill_n(pixels, pixelCount, bgPacked);

    const int inset = frameInset();

    // Subtle macOS-style top inner highlight hairline on dark panels
    if (uiStyle_.topHighlightSheen && isDarkColor(backgroundColor_) && h > 2) {
        const int sheenInset = dwmActive_ ? (std::min)(w / 4, borderRadius_) : (inset + borderRadius_);
        const int ySheen = dwmActive_ ? 1 : inset;
        if (ySheen >= 0 && ySheen < h) {
            uint32_t* topRow = pixels + static_cast<size_t>(ySheen) * static_cast<size_t>(w);
            for (int x = sheenInset; x < w - sheenInset; ++x) {
                blendPixel(topRow[x], 255, 255, 255, 0.085f);
            }
        }
    }

    // Preedit divider line (adaptive for dark & light themes)
    if (!preedit_.empty()) {
        const int preeditTop = inset + padY_;
        const int dividerY = preeditTop + preeditHeight_ + preeditGap_ / 2;
        if (dividerY >= 0 && dividerY < h) {
            const COLORREF divCol = resolveDividerColor(backgroundColor_);
            const uint32_t divPacked = packBgra(GetRValue(divCol), GetGValue(divCol), GetBValue(divCol), 0xFF);
            const int xStart = clampVal(inset + padX_ + scaledPx(2), 0, w);
            const int xEnd = clampVal(w - inset - padX_ - scaledPx(2), 0, w);
            uint32_t* row = pixels + static_cast<size_t>(dividerY) * static_cast<size_t>(w);
            for (int x = xStart; x < xEnd; ++x) {
                row[x] = divPacked;
            }
        }
    }

    // Paint anti-aliased rounded highlight capsule directly in DIB
    const int itemCount = static_cast<int>(items_.size());
    for (int i = 0; i < itemCount; ++i) {
        RECT itemRc = {};
        itemRect(i, itemRc);
        if (candPerRow_ == 1) {
            itemRc.left = inset + padX_;
            itemRc.right = w - inset - padX_;
        }
        paintItemBackground(pixels, w, h, i, itemRc);
    }

    // Legacy Win10 border fallback when DWMWA_WINDOW_CORNER_PREFERENCE is unavailable
    if (!dwmActive_ && uiStyle_.borderColor.mode != UiColorMode::None && borderWidth_ > 0) {
        const COLORREF borderCol = (uiStyle_.borderColor.mode == UiColorMode::Custom)
                                       ? uiStyle_.borderColor.color
                                       : resolveAutoBorderColor(backgroundColor_);
        drawRoundedRectAA(
            pixels, w, h, rc,
            static_cast<float>(borderRadius_),
            false, RGB(0, 0, 0), 0.0f,
            static_cast<float>(borderWidth_), borderCol, 1.0f);
    }

    HGDIOBJ oldFont = ::SelectObject(memdc, font_);
    ::SetBkMode(memdc, TRANSPARENT);

    if (!preedit_.empty()) {
        RECT preeditRc = {
            inset + padX_ + itemPadX_,
            inset + padY_,
            w - inset - padX_ - itemPadX_,
            inset + padY_ + preeditHeight_};
        ::SetTextColor(memdc, textColor_);
        ::DrawTextW(memdc, preedit_.c_str(), static_cast<int>(preedit_.length()), &preeditRc,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        paintPreeditCursor(memdc, preeditRc);
    }

    for (int i = 0; i < itemCount; ++i) {
        RECT itemRc = {};
        itemRect(i, itemRc);
        if (candPerRow_ == 1) {
            itemRc.left = inset + padX_;
            itemRc.right = w - inset - padX_;
        }
        paintItemText(memdc, i, itemRc);
    }

    // Ensure every pixel carries opaque 0xFF alpha so DWM {1,1,1,1} shadow frame never shows glass bleed.
    ::GdiFlush();
    for (size_t i = 0; i < pixelCount; ++i) {
        pixels[i] |= 0xFF000000u;
    }

    ::BitBlt(hdc, 0, 0, w, h, memdc, 0, 0, SRCCOPY);

    ::SelectObject(memdc, oldFont);
    EndPaint(hwnd_, &ps);
}

void CandidateWindow::paintItemBackground(uint32_t* pixels, int bufW, int bufH, int index, const RECT& itemRc) {
    const bool selected = useCursor_ && index == currentSel_;
    if (!selected) {
        return;
    }

    const float radius = static_cast<float>(scaledPx(uiStyle_.highlightRadius));
    float strokeWidth = 0.0f;
    COLORREF strokeColor = RGB(255, 255, 255);
    float strokeAlpha = 0.0f;

    if (uiStyle_.highlightBorder.mode == UiColorMode::Custom) {
        strokeWidth = 1.0f;
        strokeColor = uiStyle_.highlightBorder.color;
        strokeAlpha = 1.0f;
    } else if (uiStyle_.highlightBorder.mode == UiColorMode::Auto) {
        // Low-contrast subtle highlights (such as macOS Graphite) get a soft inner hairline for depth.
        if (colorManhattanDistance(backgroundColor_, highlightColor_) < 110) {
            strokeWidth = 1.0f;
            strokeColor = isDarkColor(backgroundColor_) ? RGB(255, 255, 255) : RGB(0, 0, 0);
            strokeAlpha = isDarkColor(backgroundColor_) ? 0.11f : 0.09f;
        }
    }

    drawRoundedRectAA(
        pixels, bufW, bufH, itemRc, radius,
        true, highlightColor_, 1.0f,
        strokeWidth, strokeColor, strokeAlpha);
}

void CandidateWindow::paintItemText(HDC hdc, int index, const RECT& itemRc) {
    const bool selected = useCursor_ && index == currentSel_;

    RECT selRc = itemRc;
    selRc.left += itemPadX_;
    selRc.right = selRc.left + selKeyWidth_;

    RECT textRc = itemRc;
    textRc.left = selRc.right + labelGap_;
    textRc.right = textRc.left + itemTextWidth(index);

    const int cmtW = itemCommentWidth(index);
    RECT commentRc = textRc;
    if (candPerRow_ == 1 && uiStyle_.commentAlignRight && cmtW > 0) {
        commentRc.right = itemRc.right - itemPadX_;
        commentRc.left = (std::max)(textRc.right + commentGap_, commentRc.right - cmtW);
    } else {
        commentRc.left = textRc.right + commentGap_;
        commentRc.right = commentRc.left + cmtW;
    }

    const COLORREF textColor = selected ? highlightTextColor_ : textColor_;
    const COLORREF selColor = selected
                                  ? resolveLabelColor(uiStyle_.highlightLabelColor, highlightTextColor_, highlightColor_, true)
                                  : resolveLabelColor(uiStyle_.labelColor, textColor_, backgroundColor_, false);
    const COLORREF commentColor = selected ? commentHighlightColor_ : commentColor_;

    const std::wstring label = formatSelKey(selKeys_[index]);
    const COLORREF oldColor = ::SetTextColor(hdc, selColor);
    HGDIOBJ oldFont = ::SelectObject(hdc, labelFont_ ? labelFont_ : font_);
    const UINT labelAlign = uiStyle_.showLabelDot ? DT_RIGHT : DT_CENTER;
    ::DrawTextW(hdc, label.c_str(), static_cast<int>(label.length()), &selRc,
                labelAlign | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    ::SelectObject(hdc, font_);
    ::SetTextColor(hdc, textColor);
    const CandidateUiItem& item = items_[index];
    ::DrawTextW(hdc, item.text.c_str(), static_cast<int>(item.text.length()), &textRc,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    if (!item.comment.empty() && commentFont_) {
        ::SelectObject(hdc, commentFont_);
        ::SetTextColor(hdc, commentColor);
        ::DrawTextW(hdc, item.comment.c_str(), static_cast<int>(item.comment.length()), &commentRc,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    ::SelectObject(hdc, oldFont);
    ::SetTextColor(hdc, oldColor);
}

void CandidateWindow::paintPreeditCursor(HDC hdc, const RECT& preeditRc) {
    if (preedit_.empty()) {
        return;
    }

    const int cursor = (std::max)(0, (std::min)(preeditCursor_, static_cast<int>(preedit_.length())));
    SIZE beforeSize = {};
    if (cursor > 0) {
        ::GetTextExtentPoint32W(hdc, preedit_.c_str(), cursor, &beforeSize);
    }
    const int cursorX = preeditRc.left + static_cast<int>(beforeSize.cx);
    const int cursorWidth = (std::max)(1, scaledPx(2));
    RECT cursorRc = {
        cursorX,
        preeditRc.top + 1,
        cursorX + cursorWidth,
        preeditRc.bottom - 1};
    HBRUSH cursorBrush = ::CreateSolidBrush(textColor_);
    ::FillRect(hdc, &cursorRc, cursorBrush);
    ::DeleteObject(cursorBrush);
}

int CandidateWindow::hitTestCandidate(POINT pt) const {
    if (items_.empty()) {
        return -1;
    }

    RECT clientRc = {};
    ::GetClientRect(hwnd_, &clientRc);
    const int inset = frameInset();
    for (int i = 0, n = static_cast<int>(items_.size()); i < n; ++i) {
        RECT rect = {};
        itemRect(i, rect);
        if (candPerRow_ == 1) {
            rect.left = inset + padX_;
            rect.right = clientRc.right - inset - padX_;
        }
        if (::PtInRect(&rect, pt)) {
            return i;
        }
    }
    return -1;
}

void CandidateWindow::onLButtonDown(WPARAM wp, LPARAM lp) {
    POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    const int hitIndex = hitTestCandidate(pt);
    if (hitIndex >= 0) {
        pressedSel_ = hitIndex;
        draggingWindow_ = false;
        ::SetCapture(hwnd_);
        return;
    }

    pressedSel_ = -1;
    draggingWindow_ = true;
    Ime::ImeWindow::onLButtonDown(wp, lp);
}

void CandidateWindow::onLButtonUp(WPARAM wp, LPARAM lp) {
    const bool hadCapture = ::GetCapture() == hwnd_;
    if (hadCapture) {
        ::ReleaseCapture();
    }

    if (draggingWindow_) {
        draggingWindow_ = false;
        Ime::ImeWindow::onLButtonUp(wp, lp);
        return;
    }

    POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    const int hitIndex = hitTestCandidate(pt);
    if (pressedSel_ >= 0 && hitIndex >= 0 &&
        (hitIndex == currentSel_ || hitIndex == pressedSel_)) {
        if (auto* textService = static_cast<Moqi::TextService*>(textService_)) {
            textService->selectCandidate(hitIndex);
        }
    }
    pressedSel_ = -1;
}

void CandidateWindow::onMouseMove(WPARAM wp, LPARAM lp) {
    if (!trackingMouse_) {
        TRACKMOUSEEVENT tme = {};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd_;
        if (::TrackMouseEvent(&tme)) {
            trackingMouse_ = true;
        }
    }

    if (draggingWindow_) {
        Ime::ImeWindow::onMouseMove(wp, lp);
        return;
    }
}

void CandidateWindow::onMouseLeave() {
    trackingMouse_ = false;
}

void CandidateWindow::onMouseWheel(WPARAM wp, LPARAM) {
    const short delta = GET_WHEEL_DELTA_WPARAM(wp);
    if (delta == 0) {
        return;
    }
    if (auto* textService = static_cast<Moqi::TextService*>(textService_)) {
        textService->changeCandidatePage(delta > 0);
    }
}

void CandidateWindow::itemRect(int index, RECT& rect) const {
    const int row = index / candPerRow_;
    const int inset = frameInset();
    int x = inset + padX_;
    const int rowStart = row * candPerRow_;
    for (int i = rowStart; i < index; ++i) {
        x += itemWidth(i) + colSpacing_;
    }
    rect.left = x;
    rect.top = contentTop_ + row * (itemHeight_ + rowSpacing_);
    rect.right = rect.left + itemWidth(index);
    rect.bottom = rect.top + itemHeight_;
}

int CandidateWindow::itemWidth(int index) const {
    if (index >= 0 && index < static_cast<int>(itemWidths_.size())) {
        return itemWidths_[index];
    }
    const int commentSectionWidth = commentWidth_ > 0 ? commentGap_ + commentWidth_ : 0;
    return itemPadX_ * 2 + selKeyWidth_ + labelGap_ + textWidth_ + commentSectionWidth;
}

int CandidateWindow::itemTextWidth(int index) const {
    if (index >= 0 && index < static_cast<int>(itemTextWidths_.size())) {
        return itemTextWidths_[index];
    }
    return textWidth_;
}

int CandidateWindow::itemCommentWidth(int index) const {
    if (index >= 0 && index < static_cast<int>(itemCommentWidths_.size())) {
        return itemCommentWidths_[index];
    }
    return commentWidth_;
}

void CandidateWindow::applyWindowShape(bool redraw) {
    if (!hwnd_) {
        return;
    }
    if (dwmActive_) {
        return;
    }

    RECT rc = {};
    ::GetClientRect(hwnd_, &rc);
    if (rc.right <= rc.left || rc.bottom <= rc.top) {
        return;
    }

    const BOOL bRedraw = redraw ? TRUE : FALSE;
    if (borderRadius_ <= 0) {
        ::SetWindowRgn(hwnd_, nullptr, bRedraw);
        return;
    }

    HRGN region = ::CreateRoundRectRgn(
        rc.left, rc.top, rc.right + 1, rc.bottom + 1,
        borderRadius_ * 2, borderRadius_ * 2);
    ::SetWindowRgn(hwnd_, region, bRedraw);
}

} // namespace Moqi
