//
//	Copyright (C) 2013 Hong Jen Yee (PCMan) <pcman.tw@gmail.com>
//
//	This library is free software; you can redistribute it and/or
//	modify it under the terms of the GNU Library General Public
//	License as published by the Free Software Foundation; either
//	version 2 of the License, or (at your option) any later version.
//
//	This library is distributed in the hope that it will be useful,
//	but WITHOUT ANY WARRANTY; without even the implied warranty of
//	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
//	Library General Public License for more details.
//
//	You should have received a copy of the GNU Library General Public
//	License along with this library; if not, write to the
//	Free Software Foundation, Inc., 51 Franklin St, Fifth Floor,
//	Boston, MA  02110-1301, USA.
//

#include "MoqiTextService.h"
#include <assert.h>
#include <string>
#include <algorithm>
#include <libIME2/src/DebugLogConfig.h>
#include <libIME2/src/DebugLogFile.h>
#include <libIME2/src/ComPtr.h>
#include <libIME2/src/Utils.h>
#include <libIME2/src/LangBarButton.h>
#include "MoqiImeModule.h"
#include "resource.h"
#include <Shellapi.h>
#include <sys/stat.h>
#include <cwctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>

using namespace std;

namespace Moqi {

namespace {

std::wstring currentProcessPath();
std::wstring processBaseName(const std::wstring& imagePath);
std::wstring timestampNow();
std::wstring formatDebugLogLine(const std::wstring& message);
constexpr wchar_t kDefaultCommentFontFace[] = L"Consolas";
constexpr ULONGLONG kCandidateWindowMoveThrottleMs = 50;

// Dynamic DPI API helpers (no static link to shcore.lib; safe on Win7~Win11, 32/64-bit)
constexpr int kDpiAwarenessUnaware = 0;
constexpr int kDpiAwarenessSystemAware = 1;
constexpr int kDpiAwarenessPerMonitorAware = 2;
constexpr int kMdtEffectiveDpi = 0;

using FnGetDpiForWindow = UINT(WINAPI*)(HWND);
using FnGetDpiForSystem = UINT(WINAPI*)();
using FnGetWindowDpiAwarenessContext = HANDLE(WINAPI*)(HWND);
using FnGetAwarenessFromDpiAwarenessContext = int(WINAPI*)(HANDLE);
using FnGetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);

struct User32DpiApi {
	FnGetDpiForWindow getDpiForWindow = nullptr;
	FnGetDpiForSystem getDpiForSystem = nullptr;
	FnGetWindowDpiAwarenessContext getWindowDpiAwarenessContext = nullptr;
	FnGetAwarenessFromDpiAwarenessContext getAwarenessFromDpiAwarenessContext = nullptr;

	static const User32DpiApi& instance() {
		static const User32DpiApi api = []() {
			User32DpiApi out;
			if (HMODULE user32 = ::GetModuleHandleW(L"user32.dll")) {
				out.getDpiForWindow = reinterpret_cast<FnGetDpiForWindow>(
					::GetProcAddress(user32, "GetDpiForWindow"));
				out.getDpiForSystem = reinterpret_cast<FnGetDpiForSystem>(
					::GetProcAddress(user32, "GetDpiForSystem"));
				out.getWindowDpiAwarenessContext = reinterpret_cast<FnGetWindowDpiAwarenessContext>(
					::GetProcAddress(user32, "GetWindowDpiAwarenessContext"));
				out.getAwarenessFromDpiAwarenessContext = reinterpret_cast<FnGetAwarenessFromDpiAwarenessContext>(
					::GetProcAddress(user32, "GetAwarenessFromDpiAwarenessContext"));
			}
			return out;
		}();
		return api;
	}
};

inline bool isValidDpi(UINT dpi) {
	return dpi >= 48 && dpi <= 480;
}

int querySystemFallbackDpi() {
	const auto& api = User32DpiApi::instance();
	if (api.getDpiForSystem) {
		const UINT dpi = api.getDpiForSystem();
		if (isValidDpi(dpi)) {
			return static_cast<int>(dpi);
		}
	}
	int dpi = 96;
	HDC hdc = ::GetDC(NULL);
	if (hdc) {
		const int cap = ::GetDeviceCaps(hdc, LOGPIXELSY);
		if (cap >= 48 && cap <= 480) {
			dpi = cap;
		}
		::ReleaseDC(NULL, hdc);
	}
	return dpi;
}

int queryMonitorDpi(HMONITOR monitor) {
	if (!monitor) {
		return 0;
	}
	static const FnGetDpiForMonitor fnGetDpiForMonitor = []() -> FnGetDpiForMonitor {
		HMODULE shcore = ::GetModuleHandleW(L"shcore.dll");
		if (!shcore) {
			shcore = ::LoadLibraryW(L"shcore.dll");
		}
		return shcore
			? reinterpret_cast<FnGetDpiForMonitor>(::GetProcAddress(shcore, "GetDpiForMonitor"))
			: nullptr;
	}();
	if (fnGetDpiForMonitor) {
		UINT dpiX = 0;
		UINT dpiY = 0;
		if (SUCCEEDED(fnGetDpiForMonitor(monitor, kMdtEffectiveDpi, &dpiX, &dpiY))) {
			const UINT chosen = isValidDpi(dpiY) ? dpiY : dpiX;
			if (isValidDpi(chosen)) {
				return static_cast<int>(chosen);
			}
		}
	}
	return 0;
}

int queryWindowAwareness(HWND hwnd) {
	if (!hwnd) {
		return -1;
	}
	const auto& api = User32DpiApi::instance();
	if (api.getWindowDpiAwarenessContext && api.getAwarenessFromDpiAwarenessContext) {
		HANDLE ctx = api.getWindowDpiAwarenessContext(hwnd);
		if (ctx) {
			return api.getAwarenessFromDpiAwarenessContext(ctx);
		}
	}
	return -1;
}

HWND resolveSessionOwnerWindow(Ime::EditSession* session) {
	HWND hwnd = nullptr;
	if (session) {
		if (ITfContext* context = session->context()) {
			ITfContextView* view = nullptr;
			if (SUCCEEDED(context->GetActiveView(&view)) && view) {
				view->GetWnd(&hwnd);
				view->Release();
			}
		}
	}
	if (!hwnd) {
		hwnd = ::GetFocus();
	}
	if (!hwnd) {
		hwnd = ::GetForegroundWindow();
	}
	return hwnd;
}

int queryEffectiveDpi(HWND candidateHwnd, HWND ownerHwnd, const POINT* anchorPt) {
	const auto& api = User32DpiApi::instance();
	HWND probeHwnd = candidateHwnd ? candidateHwnd : ownerHwnd;
	const int awareness = queryWindowAwareness(probeHwnd);

	// 1. DPI-unaware windows are bitmap-scaled by DWM from 96 DPI.
	if (awareness == kDpiAwarenessUnaware) {
		return 96;
	}

	// 2. System-DPI-aware windows are bitmap-scaled by DWM relative to their process system DPI.
	if (awareness == kDpiAwarenessSystemAware) {
		if (api.getDpiForWindow && probeHwnd) {
			const UINT winDpi = api.getDpiForWindow(probeHwnd);
			if (isValidDpi(winDpi)) {
				return static_cast<int>(winDpi);
			}
		}
		return querySystemFallbackDpi();
	}

	// 3. Per-Monitor-aware (v1/v2) or legacy OS: resolve directly from the target monitor.
	if (anchorPt) {
		HMONITOR mon = ::MonitorFromPoint(*anchorPt, MONITOR_DEFAULTTONEAREST);
		const int monDpi = queryMonitorDpi(mon);
		if (monDpi > 0) {
			return monDpi;
		}
	}
	if (ownerHwnd) {
		HMONITOR mon = ::MonitorFromWindow(ownerHwnd, MONITOR_DEFAULTTONEAREST);
		const int monDpi = queryMonitorDpi(mon);
		if (monDpi > 0) {
			return monDpi;
		}
	}
	if (api.getDpiForWindow && candidateHwnd) {
		const UINT winDpi = api.getDpiForWindow(candidateHwnd);
		if (isValidDpi(winDpi)) {
			return static_cast<int>(winDpi);
		}
	}
	return querySystemFallbackDpi();
}

bool callClientFilterKeyDown(Client* client, Ime::KeyEvent& keyEvent, bool& sehCaught) {
	sehCaught = false;
	__try {
		return client->filterKeyDown(keyEvent);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		sehCaught = true;
		return false;
	}
}

bool callClientOnKeyDown(Client* client, Ime::KeyEvent& keyEvent, Ime::EditSession* session, bool& sehCaught) {
	sehCaught = false;
	__try {
		return client->onKeyDown(keyEvent, session);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		sehCaught = true;
		return false;
	}
}

bool callClientFilterKeyUp(Client* client, Ime::KeyEvent& keyEvent, bool& sehCaught) {
	sehCaught = false;
	__try {
		return client->filterKeyUp(keyEvent);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		sehCaught = true;
		return false;
	}
}

bool callClientOnKeyUp(Client* client, Ime::KeyEvent& keyEvent, Ime::EditSession* session, bool& sehCaught) {
	sehCaught = false;
	__try {
		return client->onKeyUp(keyEvent, session);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		sehCaught = true;
		return false;
	}
}

bool callClientOnPreservedKey(Client* client, const GUID& guid, Ime::EditSession* session, bool& sehCaught) {
	sehCaught = false;
	__try {
		return client->onPreservedKey(guid, session);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		sehCaught = true;
		return false;
	}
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
	stream << formatDebugLogLine(message) << L"\n";
}

void appendTsfDebugLog(const std::wstring& message) {
	if (!Ime::isTraceLoggingEnabled()) {
		return;
	}

	const wchar_t* localAppData = _wgetenv(L"LOCALAPPDATA");
	if (!localAppData || !*localAppData) {
		return;
	}

	std::wstring logDir = std::wstring(localAppData) + L"\\MoqiIM\\Log";
	std::wstring logPath = Ime::DebugLogFile::prepareDailyLogFilePath(
		logDir, L"tsf-debug.log");
	if (logPath.empty()) {
		return;
	}

	std::wofstream stream(logPath, std::ios::app);
	if (!stream.is_open()) {
		return;
	}
	stream << message << L"\n";
}

std::wstring toLowerCopy(std::wstring value) {
	std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
		return static_cast<wchar_t>(std::towlower(ch));
	});
	return value;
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

std::wstring currentProcessName() {
	const std::wstring exeName = processBaseName(currentProcessPath());
	return exeName.empty() ? L"<unknown>" : exeName;
}

std::wstring processPathForPid(DWORD pid) {
	if (pid == 0) {
		return L"";
	}

	HANDLE processHandle = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!processHandle) {
		return L"";
	}

	std::wstring buffer(MAX_PATH, L'\0');
	DWORD len = static_cast<DWORD>(buffer.size());
	while (!::QueryFullProcessImageNameW(processHandle, 0, &buffer[0], &len)) {
		const DWORD error = ::GetLastError();
		if (error != ERROR_INSUFFICIENT_BUFFER) {
			::CloseHandle(processHandle);
			return L"";
		}
		buffer.resize(buffer.size() * 2);
		len = static_cast<DWORD>(buffer.size());
	}

	::CloseHandle(processHandle);
	buffer.resize(len);
	return buffer;
}

std::wstring boolText(bool value) {
	return value ? L"true" : L"false";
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

std::wstring formatDebugLogLine(const std::wstring& message) {
	std::wostringstream line;
	line << L"[" << timestampNow() << L"]"
	     << L"[pid=" << ::GetCurrentProcessId() << L"]"
	     << L"[tid=" << ::GetCurrentThreadId() << L"]"
	     << L"[exe=" << currentProcessName() << L"] "
	     << message;
	return line.str();
}

void logDebug(const std::wstring& message) {
	if (!Ime::isTraceLoggingEnabled()) {
		return;
	}
	const std::wstring formatted = formatDebugLogLine(message);
	::OutputDebugStringW((formatted + L"\n").c_str());
	appendTsfDebugLog(formatted);
}

std::wstring guidToString(REFGUID guid) {
	LPOLESTR buffer = nullptr;
	if (FAILED(::StringFromCLSID(guid, &buffer))) {
		return L"<guid-convert-failed>";
	}
	std::wstring result{buffer};
	::CoTaskMemFree(buffer);
	return result;
}

std::wstring foregroundWindowSummary() {
	HWND hwnd = ::GetForegroundWindow();
	DWORD pid = 0;
	const DWORD tid = hwnd ? ::GetWindowThreadProcessId(hwnd, &pid) : 0;
	const std::wstring fgExe = processBaseName(processPathForPid(pid));
	std::wostringstream stream;
	stream << L"fg_hwnd=0x" << std::hex << reinterpret_cast<UINT_PTR>(hwnd) << std::dec
	       << L" fg_pid=" << pid
	       << L" fg_exe=" << (fgExe.empty() ? L"<unknown>" : fgExe)
	       << L" fg_tid=" << tid;
	return stream.str();
}

std::wstring keyEventSummary(const Ime::KeyEvent& keyEvent) {
	std::wostringstream stream;
	stream << L"vk=" << keyEvent.keyCode()
	       << L" char=" << keyEvent.charCode()
	       << L" scan=" << static_cast<unsigned int>(keyEvent.scanCode())
	       << L" ext=" << boolText(keyEvent.isExtended())
	       << L" repeat=" << keyEvent.repeatCount();
	return stream.str();
}

bool isOrdinaryPrintableKey(const Ime::KeyEvent& keyEvent) {
	return keyEvent.charCode() >= 0x20 &&
	       keyEvent.charCode() != 0x7f &&
	       !keyEvent.isKeyDown(VK_CONTROL) &&
	       !keyEvent.isKeyDown(VK_MENU);
}

bool shouldForceUiLessForProcess(const std::wstring& imagePath) {
	const std::wstring lowerPath = toLowerCopy(imagePath);
	const std::wstring lowerBaseName = processBaseName(lowerPath);
	if (lowerBaseName == L"war3.exe" || lowerBaseName == L"minecraft.windows.exe") {
		return true;
	}
	if ((lowerBaseName == L"javaw.exe" || lowerBaseName == L"java.exe") &&
		(lowerPath.find(L"minecraft") != std::wstring::npos ||
		 lowerPath.find(L".minecraft") != std::wstring::npos ||
		 lowerPath.find(L"mojang") != std::wstring::npos)) {
		return true;
	}
	return false;
}

bool shouldEnableDummyAnchorCompatForProcess(const std::wstring& imagePath) {
	const std::wstring lowerBaseName = processBaseName(toLowerCopy(imagePath));
	return lowerBaseName == L"steamwebhelper.exe" ||
	       lowerBaseName == L"steam.exe" ||
	       lowerBaseName == L"gameoverlayui.exe" ||
	       lowerBaseName == L"cs2.exe" ||
	       lowerBaseName == L"csgo.exe";
}

bool shouldDisableInlinePreeditForProcess(const std::wstring& imagePath) {
	const std::wstring lowerBaseName = processBaseName(toLowerCopy(imagePath));
	return lowerBaseName == L"cs2.exe" || lowerBaseName == L"csgo.exe";
}

bool shouldDisableTsfCandidateUiForProcess(const std::wstring& imagePath) {
	const std::wstring lowerBaseName = processBaseName(toLowerCopy(imagePath));
	return lowerBaseName == L"cs2.exe" || lowerBaseName == L"csgo.exe";
}

}

TextService::TextService(ImeModule* module):
	Ime::TextService(module),
	client_(nullptr),
	messageWindow_(nullptr),
	messageTimerId_(0),
	validCandidateListElementId_(false),
	candidateListElementId_(0),
	shouldShowCandidateWindowUI_(true),
	manualUiLessOverride_(false),
	autoUiLessOverride_(shouldForceUiLessForProcess(currentProcessPath())),
	autoDummyAnchorCompat_(shouldEnableDummyAnchorCompatForProcess(currentProcessPath())),
	autoInlinePreeditDisabled_(shouldDisableInlinePreeditForProcess(currentProcessPath())),
	autoDisableTsfCandidateUi_(shouldDisableTsfCandidateUiForProcess(currentProcessPath())),
	candidateWindow_(nullptr),
	showingCandidates_(false),
	pendingCandidateRecovery_(false),
	hasAppliedCandidateContent_(false),
	hasAppliedCandidateCursor_(false),
	appliedCandidateCursor_(0),
	hasLastCandidateWindowPos_(false),
	lastCandidateWindowPos_{0, 0},
	lastCandidateWindowMoveTick_(0),
	currentFontDpi_(querySystemFallbackDpi()),
	appliedFontScale_(1.0),
	updateFont_(false),
	candPerRow_(1),
	candSpacing_(20),
	selKeys_(L"1234567890"),
	candUseCursor_(true),
	candCommentFontName_(kDefaultCommentFontFace),
	candFontSize_(16),
	candCommentFontSize_(14),
	candBackgroundColor_(RGB(255, 255, 255)),
	candHighlightColor_(RGB(198, 221, 249)),
	candTextColor_(RGB(0, 0, 0)),
	candHighlightTextColor_(RGB(0, 0, 0)),
	candCommentColor_(RGB(0, 0, 0)),
	candCommentHighlightColor_(RGB(0, 0, 0)),
	inlinePreedit_(true),
	autoPairQuotes_(false),
	suppressNextCompositionTerminatedNotification_(false),
	candidatePreeditCursor_(0),
	currentLangProfile_(GUID_NULL) {
	shouldShowCandidateWindowUI_ = !effectiveUiLess();

	// font for candidate and mesasge windows
	font_ = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
	LOGFONT lf;
	GetObject(font_, sizeof(lf), &lf);
	lf.lfHeight = candFontHeight(currentFontDpi_);
	lf.lfWidth = 0;
	lf.lfWeight = FW_NORMAL;
	font_ = CreateFontIndirect(&lf);
	lf.lfHeight = candCommentFontHeight(currentFontDpi_);
	lf.lfWidth = 0;
	const std::wstring& commentFontName =
		candCommentFontName_.empty() ? std::wstring(kDefaultCommentFontFace) : candCommentFontName_;
	wcsncpy_s(lf.lfFaceName, _countof(lf.lfFaceName), commentFontName.c_str(), _TRUNCATE);
	commentFont_ = CreateFontIndirect(&lf);
}

TextService::~TextService(void) {
	if (client_) {
		closeClient();
	}

	if(popupMenu_)
		::DestroyMenu(popupMenu_);

	destroyCandidateWindow();

	if(messageWindow_)
		hideMessage();

	if(font_)
		::DeleteObject(font_);
	if(commentFont_)
		::DeleteObject(commentFont_);
}

// virtual
void TextService::onActivate() {
	std::wostringstream log;
	log << L"[onActivate] exe=" << processBaseName(currentProcessPath())
	    << L" flags=0x" << std::hex << activateFlags() << std::dec
	    << L" keyboard_open=" << boolText(isKeyboardOpened())
	    << L" is_ui_less=" << boolText(isUiLess())
	    << L" effective_ui_less=" << boolText(effectiveUiLess())
	    << L" auto_ui_less=" << boolText(autoUiLessOverride_)
	    << L" inline_preedit=" << boolText(inlinePreedit_)
	    << L" effective_inline_preedit=" << boolText(effectiveInlinePreedit())
	    << L" auto_inline_preedit_disabled=" << boolText(autoInlinePreeditDisabled_)
	    << L" auto_disable_tsf_candidate_ui=" << boolText(autoDisableTsfCandidateUi_)
	    << L" dummy_anchor_compat=" << boolText(autoDummyAnchorCompat_)
	    << L" manual_ui_less=" << boolText(manualUiLessOverride_)
	    << L" " << foregroundWindowSummary();
	logDebug(log.str());
	ensureClientForCurrentProfile(L"onActivate");
}

// virtual
void TextService::onDeactivate() {
	logDebug(L"[onDeactivate] exe=" + processBaseName(currentProcessPath()) + L" " + foregroundWindowSummary());
	if(client_) {
		closeClient();
	}
}

// virtual
void TextService::onFocus() {
}

// virtual
void TextService::onSetFocus() {
	std::wostringstream log;
	log << L"[onSetFocus] exe=" << processBaseName(currentProcessPath())
		<< L" showing_candidates=" << boolText(showingCandidates_)
		<< L" pending_candidate_recovery=" << boolText(pendingCandidateRecovery_)
		<< L" " << foregroundWindowSummary();
	logDebug(log.str());
}

// virtual
void TextService::onKillFocus() {
	std::wostringstream log;
	log << L"[onKillFocus] exe=" << processBaseName(currentProcessPath())
		<< L" showing_candidates=" << boolText(showingCandidates_)
		<< L" pending_candidate_recovery=" << boolText(pendingCandidateRecovery_)
		<< L" " << foregroundWindowSummary();
	logDebug(log.str());
}

// virtual
void TextService::onSetThreadFocus() {
	std::wostringstream log;
	log << L"[onSetThreadFocus] exe=" << processBaseName(currentProcessPath())
	    << L" keyboard_open=" << boolText(isKeyboardOpened())
	    << L" effective_ui_less=" << boolText(effectiveUiLess())
	    << L" showing_candidates=" << boolText(showingCandidates_)
	    << L" pending_candidate_recovery=" << boolText(pendingCandidateRecovery_)
	    << L" " << foregroundWindowSummary();
	logDebug(log.str());
	ensureClientForCurrentProfile(L"onSetThreadFocus");
}

// virtual
void TextService::onKillThreadFocus() {
	std::wostringstream log;
	log << L"[onKillThreadFocus] exe=" << processBaseName(currentProcessPath())
		<< L" showing_candidates=" << boolText(showingCandidates_)
		<< L" pending_candidate_recovery=" << boolText(pendingCandidateRecovery_)
		<< L" " << foregroundWindowSummary();
	logDebug(log.str());
	if (showingCandidates_ && !shouldShowCandidateWindowUI_) {
		hideCandidates(true);
	}
}

// virtual
bool TextService::filterKeyDown(Ime::KeyEvent& keyEvent) {
	logDebug(L"[filterKeyDown] " + keyEventSummary(keyEvent) +
		L" client=" + boolText(client_ != nullptr) +
		L" keyboard_open=" + boolText(isKeyboardOpened()) +
		L" effective_ui_less=" + boolText(effectiveUiLess()));
	// if (keyEvent.isKeyToggled(VK_CAPITAL))
	//	return true;
	if (!client_ && !ensureClientForCurrentProfile(L"filterKeyDown")) {
		if (isOrdinaryPrintableKey(keyEvent)) {
			logDebug(L"[filterKeyDown] passing through printable key while client is not ready " + keyEventSummary(keyEvent));
			return false;
		}
		return false;
	}
	try {
		bool sehCaught = false;
		const bool result = callClientFilterKeyDown(client_.get(), keyEvent, sehCaught);
		if (sehCaught) {
			logDebug(L"[filterKeyDown] caught SEH exception from client");
			closeClient();
		}
		return result;
	}
	catch (...) {
		logDebug(L"[filterKeyDown] caught exception from client");
		closeClient();
		return false;
	}
}

// virtual
bool TextService::onKeyDown(Ime::KeyEvent& keyEvent, Ime::EditSession* session) {
	logDebug(L"[onKeyDown] " + keyEventSummary(keyEvent) +
		L" client=" + boolText(client_ != nullptr));
	//if (keyEvent.isKeyToggled(VK_CAPITAL))
	//	return true;
	if (!client_)
		return false;
	try {
		bool sehCaught = false;
		const bool result = callClientOnKeyDown(client_.get(), keyEvent, session, sehCaught);
		if (sehCaught) {
			logDebug(L"[onKeyDown] caught SEH exception from client");
			closeClient();
		}
		return result;
	}
	catch (...) {
		logDebug(L"[onKeyDown] caught exception from client");
		closeClient();
		return false;
	}
}

// virtual
bool TextService::filterKeyUp(Ime::KeyEvent& keyEvent) {
	logDebug(L"[filterKeyUp] " + keyEventSummary(keyEvent) +
		L" client=" + boolText(client_ != nullptr));
	if(!client_)
		return false;
	try {
		bool sehCaught = false;
		const bool result = callClientFilterKeyUp(client_.get(), keyEvent, sehCaught);
		if (sehCaught) {
			logDebug(L"[filterKeyUp] caught SEH exception from client");
			closeClient();
		}
		return result;
	}
	catch (...) {
		logDebug(L"[filterKeyUp] caught exception from client");
		closeClient();
		return false;
	}
}

// virtual
bool TextService::onKeyUp(Ime::KeyEvent& keyEvent, Ime::EditSession* session) {
	logDebug(L"[onKeyUp] " + keyEventSummary(keyEvent) +
		L" client=" + boolText(client_ != nullptr));
	if(!client_)
		return false;
	try {
		bool sehCaught = false;
		const bool result = callClientOnKeyUp(client_.get(), keyEvent, session, sehCaught);
		if (sehCaught) {
			logDebug(L"[onKeyUp] caught SEH exception from client");
			closeClient();
		}
		return result;
	}
	catch (...) {
		logDebug(L"[onKeyUp] caught exception from client");
		closeClient();
		return false;
	}
}

bool TextService::highlightCandidate(int index) {
	if (!client_)
		return false;
	return client_->highlightCandidate(index);
}

bool TextService::selectCandidate(int index) {
	if (!client_)
		return false;
	return client_->selectCandidate(index);
}

bool TextService::changeCandidatePage(bool backward) {
	if (!client_)
		return false;
	return client_->changePage(backward);
}

// virtual
bool TextService::onPreservedKey(const GUID& guid) {
	if(!client_)
		return false;
	// some preserved keys registered in ctor are pressed
	return client_->onPreservedKey(guid);
}

STDMETHODIMP TextService::OnPreservedKey(ITfContext* pContext, REFGUID rguid, BOOL* pfEaten) {
	if (pfEaten == nullptr) {
		return S_OK;
	}
	*pfEaten = FALSE;
	if (!client_ || pContext == nullptr || isKeyboardDisabled(pContext) || !isKeyboardOpened()) {
		return S_OK;
	}

	HRESULT sessionResult = E_FAIL;
	bool sehCaught = false;
	auto session = Ime::ComPtr<Ime::EditSession>::make(
		pContext,
		[&](Ime::EditSession* session, TfEditCookie cookie) {
			*pfEaten = callClientOnPreservedKey(client_.get(), rguid, session, sehCaught);
		}
	);
	pContext->RequestEditSession(clientId(), session, TF_ES_SYNC | TF_ES_READWRITE, &sessionResult);
	if (sehCaught) {
		logDebug(L"[onPreservedKey] SEH caught while handling preserved key");
		*pfEaten = FALSE;
	}
	if (FAILED(sessionResult)) {
		logDebug(L"[onPreservedKey] RequestEditSession failed hr=" + std::to_wstring(static_cast<long>(sessionResult)));
		*pfEaten = onPreservedKey(rguid);
	}
	return S_OK;
}


// virtual
bool TextService::onCommand(UINT id, CommandType type) {
	if(!client_)
		return false;
	return client_->onCommand(id, type);
}


// called when a language bar button needs a menu
// virtual
bool TextService::onMenu(LangBarButton* btn, ITfMenu* pMenu) {
	if (client_ != nullptr) {
		return client_->onMenu(btn, pMenu);
	}
	return false;
}

// called when a language bar button needs a menu
// virtual
HMENU TextService::onMenu(LangBarButton* btn) {
	if (client_ != nullptr) {
		return client_->onMenu(btn);
	}
	return NULL;
}


// virtual
void TextService::onCompartmentChanged(const GUID& key) {
	Ime::TextService::onCompartmentChanged(key);
	if(client_)
		client_->onCompartmentChanged(key);
}

// called when the keyboard is opened or closed
// virtual
void TextService::onKeyboardStatusChanged(bool opened) {
	Ime::TextService::onKeyboardStatusChanged(opened);
	if(client_)
		client_->onKeyboardStatusChanged(opened);
	if(opened) { // keyboard is opened
	}
	else { // keyboard is closed
		if(isComposing()) {
			// end current composition if needed
			if(auto context = currentContext()) {
				endComposition(context);
			}
		}
		if(showingCandidates()) // disable candidate window if it's opened
			hideCandidates();
		hideMessage(); // hide message window, if there's any
	}
}

// called just before current composition is terminated for doing cleanup.
// if forced is true, the composition is terminated by others, such as
// the input focus is grabbed by another application.
// if forced is false, the composition is terminated gracefully by endComposition().
// virtual
void TextService::onCompositionTerminated(bool forced) {
	// we do special handling here for forced composition termination.
	if (!forced && suppressNextCompositionTerminatedNotification_) {
		suppressNextCompositionTerminatedNotification_ = false;
		return;
	}
	if(forced) {
		const bool shouldPreserveCandidateRecovery =
			showingCandidates_ || !candidatePreedit_.empty() || !candidates_.empty();
		std::wostringstream log;
		log << L"[onCompositionTerminated] forced=true"
			<< L" showing_candidates=" << boolText(showingCandidates_)
			<< L" candidate_count=" << candidates_.size()
			<< L" preedit_len=" << candidatePreedit_.length()
			<< L" preserve_candidate_recovery=" << boolText(shouldPreserveCandidateRecovery);
		logDebug(log.str());
		// we're still editing our composition and have something in the preedit buffer.
		// however, some other applications grabs the focus and force us to terminate
		// our composition.
		if (showingCandidates()) // disable candidate window if it's opened
			hideCandidates(shouldPreserveCandidateRecovery);
		hideMessage(); // hide message window, if there's any
	}
	else {
		logDebug(L"[onCompositionTerminated] forced=false");
	}
	if(client_)
		client_->onCompositionTerminated(forced);
}

void TextService::onLangProfileActivated(REFIID lang) {
	logDebug(L"[onLangProfileActivated] profile=" + guidToString(lang) +
		L" exe=" + processBaseName(currentProcessPath()) +
		L" " + foregroundWindowSummary());
	currentLangProfile_ = lang;
	// Sometimes, Windows does not deactivate the old language profile before
	// activating the new one. So here we do it by ourselves.
	// If a new profile is activated, but there is an old one remaining active,
	// deactive it first.
	if (client_ != nullptr)
		closeClient();

	// create a new client connection to the input method server for the language profile
	try {
		client_ = std::make_unique<Client>(this, lang);
		client_->onActivate();
	}
	catch (...) {
		logDebug(L"[onLangProfileActivated] caught exception while creating client");
		closeClient();
	}
}

void TextService::onLangProfileDeactivated(REFIID lang) {
	logDebug(L"[onLangProfileDeactivated] profile=" + guidToString(lang) +
		L" exe=" + processBaseName(currentProcessPath()) +
		L" " + foregroundWindowSummary());
	closeClient();
	if (::IsEqualGUID(currentLangProfile_, lang)) {
		currentLangProfile_ = GUID_NULL;
	}
}

void TextService::onLayoutChange(ITfContext* context, TfLayoutCode code, ITfContextView* view) {
	if (code != TF_LC_CHANGE || !context || !hasCandidateWindow()) {
		return;
	}

	auto editSession = Ime::ComPtr<Ime::EditSession>::make(
		Ime::ComPtr<ITfContext>(context),
		[this](Ime::EditSession* session, TfEditCookie cookie) {
			updateCandidatesWindow(session);
			updateMessageWindow(session);
		}
	);

	HRESULT sessionResult = E_FAIL;
	context->RequestEditSession(clientId(), editSession, TF_ES_ASYNCDONTCARE | TF_ES_READ, &sessionResult);

	std::wostringstream log;
	log << L"[onLayoutChange] code=" << code
		<< L" requested=" << boolText(SUCCEEDED(sessionResult))
		<< L" has_candidate_window=" << boolText(hasCandidateWindow());
	logDebug(log.str());
}

bool TextService::ensureCandidateWindowValid(const wchar_t* reason) {
	if (!candidateWindow_) {
		return false;
	}
	if (candidateWindow_->isWindow()) {
		return true;
	}

	std::wostringstream log;
	log << L"[TextService::" << reason << L"] candidate window hwnd invalid; recreating";
	appendCandidateWindowLog(log.str());

	endCandidateUiElement(reason);

	candidateWindow_ = nullptr;
	invalidateCandidateUiCache();
	return false;
}

void TextService::beginCandidateUiElement(const wchar_t* reason) {
	if (!candidateWindow_ || validCandidateListElementId_) {
		return;
	}
	const wchar_t* tag = reason ? reason : L"unknown";
	shouldShowCandidateWindowUI_ = !effectiveUiLess();
	auto elementMgr = Ime::ComPtr<ITfUIElementMgr>::queryFrom(threadMgr());
	if (elementMgr) {
		BOOL pbShow = shouldShowCandidateWindowUI_ ? TRUE : FALSE;
		const HRESULT hr = elementMgr->BeginUIElement(candidateWindow_, &pbShow, &candidateListElementId_);
		if (hr == S_OK) {
			validCandidateListElementId_ = true;
			shouldShowCandidateWindowUI_ = !effectiveUiLess() && pbShow != FALSE;
			std::wostringstream log;
			log << L"[TextService::" << tag << L"] BeginUIElement success pbShow=" << pbShow
				<< L" elementId=" << candidateListElementId_;
			appendCandidateWindowLog(log.str());
		}
		else {
			validCandidateListElementId_ = false;
			candidateListElementId_ = 0;
			std::wostringstream log;
			log << L"[TextService::" << tag << L"] BeginUIElement failed hr=0x"
				<< std::hex << static_cast<unsigned long>(hr);
			appendCandidateWindowLog(log.str());
		}
	}
	else {
		appendCandidateWindowLog(std::wstring(L"[TextService::") + tag + L"] elementMgr unavailable");
	}
	if (!shouldShowCandidateWindowUI_) {
		appendCandidateWindowLog(std::wstring(L"[TextService::") + tag + L"] candidate window suppressed by UI-less host");
	}
}

void TextService::endCandidateUiElement(const wchar_t* reason) {
	if (!validCandidateListElementId_) {
		return;
	}
	const wchar_t* tag = reason ? reason : L"unknown";
	const DWORD endedId = candidateListElementId_;
	candidateListElementId_ = 0;
	validCandidateListElementId_ = false;
	auto elementMgr = Ime::ComPtr<ITfUIElementMgr>::queryFrom(threadMgr());
	if (elementMgr) {
		elementMgr->EndUIElement(endedId);
	}
	std::wostringstream log;
	log << L"[TextService::" << tag << L"] EndUIElement elementId=" << endedId;
	appendCandidateWindowLog(log.str());
}

void TextService::createCandidateWindow(Ime::EditSession* session) {
	if (!tsfCandidateUiEnabled()) {
		appendCandidateWindowLog(L"[TextService::createCandidateWindow] skipped by process policy");
		return;
	}
	ensureCandidateWindowValid(L"createCandidateWindow");
	if (!candidateWindow_) {
		appendCandidateWindowLog(L"[TextService::createCandidateWindow] creating");
		shouldShowCandidateWindowUI_ = !effectiveUiLess();
		candidateWindow_ = new Moqi::CandidateWindow(this, session); // assigning to smart ptr also inrease ref count
		candidateWindow_->Release();  // decrease ref count caused by new

		uiStyleLoader_.reloadIfChanged(true);
		candidateWindow_->beginBatchUpdate();
		candidateWindow_->setUiStyle(uiStyleLoader_.current());
		syncCandidateDpi(session, nullptr, true);
		candidateWindow_->setFont(font_);
		candidateWindow_->setCommentFont(commentFont_);
		candidateWindow_->setBackgroundColor(candBackgroundColor_);
		candidateWindow_->setHighlightColor(candHighlightColor_);
		candidateWindow_->setTextColor(candTextColor_);
		candidateWindow_->setHighlightTextColor(candHighlightTextColor_);
		candidateWindow_->setCommentColor(candCommentColor_);
		candidateWindow_->setCommentHighlightColor(candCommentHighlightColor_);
		candidateWindow_->setPreeditText(effectiveInlinePreedit() ? L"" : candidatePreedit_);
		candidateWindow_->setPreeditCursor(effectiveInlinePreedit() ? 0 : candidatePreeditCursor_);
		candidateWindow_->endBatchUpdate();
	}
}

void TextService::destroyCandidateWindow() {
	endCandidateUiElement(L"destroyCandidateWindow");
	if (candidateWindow_) {
		candidateWindow_->setPreeditText(L"");
		candidateWindow_->Show(FALSE);
		candidateWindow_ = nullptr;
		appendCandidateWindowLog(L"[TextService::destroyCandidateWindow] destroyed");
	}
	showingCandidates_ = false;
	pendingCandidateRecovery_ = false;
	candidatePreedit_.clear();
	candidatePreeditCursor_ = 0;
	invalidateCandidateUiCache();
}

void TextService::updateCandidates(Ime::EditSession* session, int pendingCursor) {
	if (!tsfCandidateUiEnabled()) {
		appendCandidateWindowLog(L"[TextService::updateCandidates] skipped by process policy");
		return;
	}
	createCandidateWindow(session);
	if (!candidateWindow_) {
		return;
	}
	candidateWindow_->syncOwner(session);

	const bool uiStyleChanged = uiStyleLoader_.reloadIfChanged(false);
	RECT prequeriedTextRect{};
	const bool hasTextRect = inputRect(session, &prequeriedTextRect);
	const POINT anchorPt{prequeriedTextRect.left, prequeriedTextRect.bottom};
	const bool dpiOrScaleChanged = syncCandidateDpi(session, hasTextRect ? &anchorPt : nullptr, true);
	const bool fontUpdated = updateFont_;
	if (updateFont_) {
		applyCandidateAppearanceNow(true);
	}

	const std::wstring renderedPreedit = effectiveInlinePreedit() ? L"" : candidatePreedit_;
	const bool contentChanged = !isCandidateContentApplied(renderedPreedit);
	bool cursorChanged = false;
	bool dirty = uiStyleChanged || dpiOrScaleChanged || fontUpdated || contentChanged;

	candidateWindow_->beginBatchUpdate();
	if (uiStyleChanged) {
		candidateWindow_->setUiStyle(uiStyleLoader_.current());
	}
	if (contentChanged) {
		candidateWindow_->clear();
		candidateWindow_->setUseCursor(candUseCursor_);
		candidateWindow_->setCandPerRow(candPerRow_);
		candidateWindow_->setCandSpacing(candSpacing_);
		candidateWindow_->setBackgroundColor(candBackgroundColor_);
		candidateWindow_->setHighlightColor(candHighlightColor_);
		candidateWindow_->setTextColor(candTextColor_);
		candidateWindow_->setHighlightTextColor(candHighlightTextColor_);
		candidateWindow_->setCommentColor(candCommentColor_);
		candidateWindow_->setCommentHighlightColor(candCommentHighlightColor_);
		candidateWindow_->setPreeditText(renderedPreedit);
		candidateWindow_->setPreeditCursor(effectiveInlinePreedit() ? 0 : candidatePreeditCursor_);

		// the items in the candidate list should not exist the
		// number of available keys used to select them.
		assert(candidates_.size() <= selKeys_.size());
		for (size_t i = 0; i < candidates_.size(); ++i) {
			candidateWindow_->add(candidates_[i], selKeys_[i]);
		}
		markCandidateContentApplied(renderedPreedit);
		hasAppliedCandidateCursor_ = false;
	}
	if (pendingCursor >= 0 && (!hasAppliedCandidateCursor_ || appliedCandidateCursor_ != pendingCursor)) {
		candidateWindow_->setCurrentSel(pendingCursor);
		appliedCandidateCursor_ = pendingCursor;
		hasAppliedCandidateCursor_ = true;
		cursorChanged = true;
		dirty = true;
	}
	if (uiStyleChanged || dpiOrScaleChanged || fontUpdated || contentChanged ||
		candidateWindow_->measuredWidth() <= 0 ||
		candidateWindow_->measuredHeight() <= 0) {
		candidateWindow_->measureLayout();
	}
	candidateWindow_->endBatchUpdate();

	const int winW = candidateWindow_->measuredWidth();
	const int winH = candidateWindow_->measuredHeight();
	RECT curRc{};
	candidateWindow_->rect(&curRc);
	POINT nextPos{curRc.left, curRc.top};
	if (computeCandidateWindowPos(
			session, winW, winH, L"updateCandidates", nextPos,
			hasTextRect ? &prequeriedTextRect : nullptr)) {
		hasLastCandidateWindowPos_ = true;
		lastCandidateWindowPos_ = nextPos;
		lastCandidateWindowMoveTick_ = ::GetTickCount64();
	}

	bool uiElementJustBegun = false;
	if (showingCandidates_ && !validCandidateListElementId_) {
		beginCandidateUiElement(L"updateCandidates");
		uiElementJustBegun = validCandidateListElementId_;
	}

	const bool wantVisible = showingCandidates_ && shouldShowCandidateWindowUI_;
	candidateWindow_->commitGeometryAndPaint(nextPos.x, nextPos.y, winW, winH, wantVisible, dirty);

	if (showingCandidates_) {
		std::wostringstream log;
		log << L"[TextService::updateCandidates] committed should_show_ui="
			<< boolText(shouldShowCandidateWindowUI_)
			<< L" rect=(" << nextPos.x << L"," << nextPos.y << L"," << winW << L"x" << winH << L")"
			<< L" dirty=" << boolText(dirty);
		appendCandidateWindowLog(log.str());
	}

	if ((uiElementJustBegun || contentChanged || cursorChanged) && validCandidateListElementId_) {
		auto elementMgr = Ime::ComPtr<ITfUIElementMgr>::queryFrom(threadMgr());
		if (elementMgr) {
			elementMgr->UpdateUIElement(candidateListElementId_);
		}
	}
}

void TextService::updateCandidatesWindow(Ime::EditSession* session) {
    if (!tsfCandidateUiEnabled() || !showingCandidates_) {
        return;
    }
    ensureCandidateWindowValid(L"updateCandidatesWindow");
    if (candidateWindow_ && candidateWindow_->isVisible()) {
        candidateWindow_->syncOwner(session);
		moveCandidateWindowToInputRect(session, L"updateCandidatesWindow", true);
    }
}

void TextService::refreshCandidates() {
	if (!tsfCandidateUiEnabled()) {
		return;
	}
	if (validCandidateListElementId_) {
		auto elementMgr = Ime::ComPtr<ITfUIElementMgr>::queryFrom(threadMgr());
		if (elementMgr) {
			elementMgr->UpdateUIElement(candidateListElementId_);
		}
	}
}

bool TextService::setCandidateCursor(int cursor) {
	if (!tsfCandidateUiEnabled()) {
		return false;
	}
	if (candidateWindow_) {
		if (hasAppliedCandidateCursor_ && appliedCandidateCursor_ == cursor) {
			return false;
		}
		candidateWindow_->setCurrentSel(cursor);
		appliedCandidateCursor_ = cursor;
		hasAppliedCandidateCursor_ = true;
		return true;
	}
	return false;
}

void TextService::invalidateCandidateUiCache() {
	appliedCandidates_.clear();
	appliedSelKeys_.clear();
	appliedCandidatePreedit_.clear();
	hasAppliedCandidateContent_ = false;
	hasAppliedCandidateCursor_ = false;
	appliedCandidateCursor_ = 0;
	hasLastCandidateWindowPos_ = false;
	lastCandidateWindowPos_ = {0, 0};
	lastCandidateWindowMoveTick_ = 0;
}

bool TextService::isCandidateContentApplied(const std::wstring& renderedPreedit) const {
	return hasAppliedCandidateContent_ &&
		appliedCandidatePreedit_ == renderedPreedit &&
		appliedCandidates_ == candidates_ &&
		appliedSelKeys_ == selKeys_;
}

void TextService::markCandidateContentApplied(const std::wstring& renderedPreedit) {
	appliedCandidatePreedit_ = renderedPreedit;
	appliedCandidates_ = candidates_;
	appliedSelKeys_ = selKeys_;
	hasAppliedCandidateContent_ = true;
}

bool TextService::computeCandidateWindowPos(
	Ime::EditSession* session, int winW, int winH, const wchar_t* reason, POINT& outPos, const RECT* prequeriedTextRect) {
	if (!candidateWindow_) {
		return false;
	}

	RECT textRect{};
	if (prequeriedTextRect) {
		textRect = *prequeriedTextRect;
	} else if (!inputRect(session, &textRect)) {
		// get the position of composition area from TSF
		std::wstring tag = L"[TextService::";
		tag += reason;
		tag += L"] inputRect unavailable";
		appendCandidateWindowLog(tag);
		return false;
	}

	const CandidateUiStyle& style = candidateWindow_->uiStyle();

	const POINT monitorAnchor{textRect.left, textRect.bottom};
	HMONITOR monitor = ::MonitorFromPoint(monitorAnchor, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi{};
	mi.cbSize = sizeof(mi);
	RECT work{0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
	if (monitor && ::GetMonitorInfoW(monitor, &mi)) {
		work = mi.rcWork;
	}

	const int gapY = candidateWindow_->scaledCaretGapY();
	const int gapX = candidateWindow_->scaledCaretGapX();
	const int screenPad = candidateWindow_->scaledPx(4);

	int anchorX = textRect.left;
	if (style.anchorToCompositionStart) {
		RECT compRect{};
		if (compositionRect(session, &compRect)) {
			const bool nonDegenerate =
				!(compRect.left == 0 && compRect.top == 0 && compRect.right == 0 && compRect.bottom == 0);
			const bool sameBand = std::abs(compRect.top - textRect.top) <= candidateWindow_->scaledPx(120);
			const bool inWorkX = compRect.left >= work.left - 32 && compRect.left <= work.right + 32;
			if (nonDegenerate && sameBand && inWorkX) {
				anchorX = compRect.left;
			}
		}
	}

	const int fallbackLineH = candidateWindow_->scaledPx(20);
	const int lineTop = (textRect.bottom > textRect.top) ? textRect.top : (textRect.top - fallbackLineH);
	const int lineBottom = textRect.bottom;
	const int belowY = lineBottom + gapY;
	const int aboveY = lineTop - winH - gapY;
	const int spaceBelow = static_cast<int>(work.bottom) - belowY;
	const int spaceAbove = (lineTop - gapY) - static_cast<int>(work.top);

	int nextX = anchorX;
	int nextY = belowY;
	bool overlapsLineVertically = false;

	if (belowY + winH <= work.bottom) {
		nextY = belowY;
	} else if (style.flipAboveWhenBottomClipped && aboveY >= work.top) {
		nextY = aboveY;
	} else if (style.flipAboveWhenBottomClipped && spaceAbove > spaceBelow) {
		nextY = (std::max)(static_cast<int>(work.top) + screenPad, aboveY);
		overlapsLineVertically = (nextY + winH > lineTop - 1);
	} else {
		nextY = (std::max)(static_cast<int>(work.top) + screenPad,
		                   static_cast<int>(work.bottom) - winH - screenPad);
		overlapsLineVertically = (nextY < lineBottom + 1 && nextY + winH > lineTop - 1);
	}

	if (overlapsLineVertically) {
		const int rightX = (std::max)(textRect.right, textRect.left) + gapX;
		const int leftX = textRect.left - winW - gapX;
		if (rightX + winW <= work.right - screenPad) {
			nextX = rightX;
		} else if (leftX >= work.left + screenPad) {
			nextX = leftX;
		}
	}

	if (nextX + winW > work.right - screenPad) {
		nextX = static_cast<int>(work.right) - winW - screenPad;
	}
	if (nextX < work.left + screenPad) {
		nextX = static_cast<int>(work.left) + screenPad;
	}
	if (nextY + winH > work.bottom) {
		nextY = static_cast<int>(work.bottom) - winH;
	}
	if (nextY < work.top) {
		nextY = static_cast<int>(work.top);
	}

	outPos = {nextX, nextY};
	return true;
}

bool TextService::moveCandidateWindowToInputRect(Ime::EditSession* session, const wchar_t* reason, bool throttleSamePosition) {
	if (!candidateWindow_) {
		return false;
	}

	RECT textRect{};
	if (!inputRect(session, &textRect)) {
		std::wstring tag = L"[TextService::";
		tag += reason;
		tag += L"] inputRect unavailable";
		appendCandidateWindowLog(tag);
		return false;
	}

	const POINT anchorPt{textRect.left, textRect.bottom};
	const bool dpiChanged = syncCandidateDpi(session, &anchorPt, true);
	if (dpiChanged) {
		candidateWindow_->beginBatchUpdate();
		candidateWindow_->measureLayout();
		candidateWindow_->endBatchUpdate();
	}

	int winW = dpiChanged ? candidateWindow_->measuredWidth() : 0;
	int winH = dpiChanged ? candidateWindow_->measuredHeight() : 0;
	if (winW <= 0 || winH <= 0) {
		candidateWindow_->size(&winW, &winH);
	}

	POINT nextPos{0, 0};
	if (!computeCandidateWindowPos(session, winW, winH, reason, nextPos, &textRect)) {
		return false;
	}

	if (dpiChanged) {
		const bool wantVisible = showingCandidates_ && shouldShowCandidateWindowUI_ && candidateWindow_->isVisible();
		candidateWindow_->commitGeometryAndPaint(nextPos.x, nextPos.y, winW, winH, wantVisible, true);
		hasLastCandidateWindowPos_ = true;
		lastCandidateWindowPos_ = nextPos;
		lastCandidateWindowMoveTick_ = ::GetTickCount64();
		std::wostringstream log;
		log << L"[TextService::" << reason << L"] dpi_rescaled dpi=" << currentFontDpi_
			<< L" left=" << nextPos.x << L" top=" << nextPos.y
			<< L" win=(" << winW << L"x" << winH << L")";
		appendCandidateWindowLog(log.str());
		return true;
	}

	RECT curRc{};
	candidateWindow_->rect(&curRc);
	if (curRc.left == nextPos.x && curRc.top == nextPos.y) {
		hasLastCandidateWindowPos_ = true;
		lastCandidateWindowPos_ = nextPos;
		return false;
	}

	const ULONGLONG now = ::GetTickCount64();
	if (throttleSamePosition && hasLastCandidateWindowPos_ &&
		lastCandidateWindowPos_.x == nextPos.x &&
		lastCandidateWindowPos_.y == nextPos.y &&
		now - lastCandidateWindowMoveTick_ < kCandidateWindowMoveThrottleMs) {
		return false;
	}

	candidateWindow_->moveWindowTo(nextPos.x, nextPos.y);
	hasLastCandidateWindowPos_ = true;
	lastCandidateWindowPos_ = nextPos;
	lastCandidateWindowMoveTick_ = now;

	std::wostringstream log;
	log << L"[TextService::" << reason << L"] moved left=" << nextPos.x
		<< L" top=" << nextPos.y
		<< L" win=(" << winW << L"x" << winH << L")";
	appendCandidateWindowLog(log.str());
	return true;
}

// show candidate list window
void TextService::showCandidates(Ime::EditSession* session, bool deferWindowShow) {
	if (!tsfCandidateUiEnabled()) {
		showingCandidates_ = true;
		pendingCandidateRecovery_ = false;
		appendCandidateWindowLog(L"[TextService::showCandidates] skipped by process policy");
		return;
	}
	// NOTE: in Windows 8 store apps, candidate window should be owned by
	// composition window, which can be returned by TextService::compositionWindow().
	// Otherwise, the candidate window cannot be shown.
	// Ime::CandidateWindow handles this internally. If you create your own
	// candidate window, you need to call TextService::isImmersive() to check
	// if we're in a Windows store app. If isImmersive() returns true,
	// The candidate window created should be a child window of the composition window.
	// Please see Ime::CandidateWindow::CandidateWindow() for an example.
	createCandidateWindow(session);
	showingCandidates_ = true;
	pendingCandidateRecovery_ = false;
	if (!deferWindowShow && candidateWindow_) {
		beginCandidateUiElement(L"showCandidates");
		candidateWindow_->syncOwner(session);
		candidateWindow_->Show(shouldShowCandidateWindowUI_ ? TRUE : FALSE);
	}
	appendCandidateWindowLog(deferWindowShow
		? L"[TextService::showCandidates] deferred"
		: L"[TextService::showCandidates] shown");
}

// hide candidate list window
void TextService::hideCandidates(bool preserveRecoveryState) {
	if (!tsfCandidateUiEnabled()) {
		endCandidateUiElement(L"hideCandidates");
		showingCandidates_ = false;
		pendingCandidateRecovery_ = preserveRecoveryState;
		appendCandidateWindowLog(L"[TextService::hideCandidates] skipped by process policy");
		return;
	}
	if (ensureCandidateWindowValid(L"hideCandidates")) {
		candidateWindow_->Show(FALSE);
		candidateWindow_->beginBatchUpdate();
		candidateWindow_->setPreeditText(L"");
		candidateWindow_->clear();
		candidateWindow_->setCurrentSel(0);
		candidateWindow_->resetStickyWidth();
		candidateWindow_->endBatchUpdate();
	}
	endCandidateUiElement(L"hideCandidates");
	invalidateCandidateUiCache();
	showingCandidates_ = false;
	pendingCandidateRecovery_ = preserveRecoveryState;
	std::wostringstream log;
	log << L"[TextService::hideCandidates] hidden preserve_recovery="
		<< boolText(preserveRecoveryState);
	appendCandidateWindowLog(log.str());
}

// message window
void TextService::showMessage(Ime::EditSession* session, std::wstring message, int duration) {
	if (effectiveUiLess()) {
		hideMessage();
		return;
	}

	// remove previous message if there's any
	hideMessage();
	int x = 0, y = 0;
	bool hasAnchor = false;
	POINT anchorPt{0, 0};
	if (isComposing()) {
		RECT rc{};
		if (inputRect(session, &rc)) {
			x = rc.left;
			y = rc.bottom;
			anchorPt = {x, y};
			hasAnchor = true;
		}
	}
	syncCandidateDpi(session, hasAnchor ? &anchorPt : nullptr, true);
	// FIXME: reuse the window whenever possible
	messageWindow_ = make_unique<Ime::MessageWindow>(this, session);
	messageWindow_->setFont(font_);
	messageWindow_->setText(message);
	messageWindow_->move(x, y);
	messageWindow_->show();

	messageTimerId_ = ::SetTimer(messageWindow_->hwnd(), 1, duration * 1000, (TIMERPROC)TextService::onMessageTimeout);
}

void TextService::updateMessageWindow(Ime::EditSession* session) {
    if (messageWindow_) {
        RECT textRect;
        // get the position of composition area from TSF
        if (inputRect(session, &textRect)) {
            // FIXME: where should we put the message window?
            messageWindow_->move(textRect.left, textRect.bottom);
        }
    }
}

void TextService::hideMessage() {
	if(messageTimerId_) {
		::KillTimer(messageWindow_->hwnd(), messageTimerId_);
		messageTimerId_ = 0;
	}
	if(messageWindow_) {
		messageWindow_ = nullptr;
	}
}

// called when the message window timeout
void TextService::onMessageTimeout() {
	hideMessage();
}

// static
void CALLBACK TextService::onMessageTimeout(HWND hwnd, UINT msg, UINT_PTR id, DWORD time) {
	Ime::MessageWindow* messageWindow = (Ime::MessageWindow*)Ime::Window::fromHwnd(hwnd);
	assert(messageWindow);
	if(messageWindow) {
		TextService* pThis = (Moqi::TextService*)messageWindow->textService();
		pThis->onMessageTimeout();
	}
}


void TextService::updateLangButtons() {
}

int TextService::candFontHeight(int dpi) const {
	const int effDpi = (dpi >= 48 && dpi <= 480) ? dpi : querySystemFallbackDpi();
	const double scale = uiStyleLoader_.current().fontScale;
	const int px = (std::max)(8, static_cast<int>(std::lround(
		static_cast<double>(candFontSize_) * scale * static_cast<double>(effDpi) / 72.0)));
	return -px;
}

int TextService::candCommentFontHeight(int dpi) const {
	const int effDpi = (dpi >= 48 && dpi <= 480) ? dpi : querySystemFallbackDpi();
	const double scale = uiStyleLoader_.current().fontScale;
	const int px = (std::max)(8, static_cast<int>(std::lround(
		static_cast<double>(candCommentFontSize_) * scale * static_cast<double>(effDpi) / 72.0)));
	return -px;
}

int TextService::resolveTargetDpi(Ime::EditSession* session, const POINT* anchorPt) const {
	HWND candHwnd = candidateWindow_ ? candidateWindow_->hwnd() : nullptr;
	HWND ownerHwnd = resolveSessionOwnerWindow(session);
	return queryEffectiveDpi(candHwnd, ownerHwnd, anchorPt);
}

bool TextService::syncCandidateDpi(Ime::EditSession* session, const POINT* anchorPt, bool deferRefresh) {
	const int targetDpi = resolveTargetDpi(session, anchorPt);
	const double targetScale = uiStyleLoader_.current().fontScale;
	const bool dpiChanged = (targetDpi != currentFontDpi_);
	const bool scaleChanged = (std::fabs(targetScale - appliedFontScale_) >= 0.001);
	if (candidateWindow_) {
		candidateWindow_->setEffectiveDpi(targetDpi);
	}
	if (!dpiChanged && !scaleChanged) {
		return false;
	}
	currentFontDpi_ = targetDpi;
	appliedFontScale_ = targetScale;
	updateFont_ = true;
	applyCandidateAppearanceNow(deferRefresh);
	std::wostringstream log;
	log << L"[TextService::syncCandidateDpi] target_dpi=" << targetDpi
		<< L" font_scale=" << targetScale
		<< L" defer=" << boolText(deferRefresh);
	appendCandidateWindowLog(log.str());
	return true;
}

void TextService::onCandidateWindowDpiChanged(int dpi) {
	if (dpi < 48 || dpi > 480 || !candidateWindow_) {
		return;
	}
	const int awareness = queryWindowAwareness(candidateWindow_->hwnd());
	if (awareness == kDpiAwarenessUnaware || awareness == kDpiAwarenessSystemAware) {
		return;
	}
	candidateWindow_->setEffectiveDpi(dpi);
	if (dpi == currentFontDpi_) {
		return;
	}
	currentFontDpi_ = dpi;
	appliedFontScale_ = uiStyleLoader_.current().fontScale;
	updateFont_ = true;
	applyCandidateAppearanceNow(false);
}

void TextService::applyCandidateAppearanceNow(bool deferRefresh) {
	if (!updateFont_) {
		return;
	}

	HFONT oldFont = font_;
	HFONT oldCommentFont = commentFont_;
	HFONT baseFont = oldFont ? oldFont : (HFONT)GetStockObject(DEFAULT_GUI_FONT);

	LOGFONT lf{};
	GetObject(baseFont, sizeof(lf), &lf);

	lf.lfHeight = candFontHeight(currentFontDpi_);
	lf.lfWidth = 0;
	lf.lfWeight = FW_NORMAL;
	if (!candFontName_.empty()) {
		wcsncpy_s(lf.lfFaceName, _countof(lf.lfFaceName), candFontName_.c_str(), _TRUNCATE);
	}
	HFONT newFont = CreateFontIndirect(&lf);

	lf.lfHeight = candCommentFontHeight(currentFontDpi_);
	lf.lfWidth = 0;
	const std::wstring& commentFontName =
		candCommentFontName_.empty() ? std::wstring(kDefaultCommentFontFace) : candCommentFontName_;
	wcsncpy_s(lf.lfFaceName, _countof(lf.lfFaceName), commentFontName.c_str(), _TRUNCATE);
	HFONT newCommentFont = CreateFontIndirect(&lf);

	font_ = newFont;
	commentFont_ = newCommentFont;
	updateFont_ = false;

	if (messageWindow_) {
		messageWindow_->setFont(font_);
	}
	if (candidateWindow_) {
		candidateWindow_->beginBatchUpdate();
		candidateWindow_->resetStickyWidth();
		candidateWindow_->setEffectiveDpi(currentFontDpi_);
		candidateWindow_->setFont(font_);
		candidateWindow_->setCommentFont(commentFont_);
		candidateWindow_->endBatchUpdate();
	}

	if (oldFont) {
		::DeleteObject(oldFont);
	}
	if (oldCommentFont) {
		::DeleteObject(oldCommentFont);
	}

	if (!deferRefresh) {
		refreshCandidateAppearance();
	}
}

void TextService::refreshCandidateAppearance() {
	if (!candidateWindow_) {
		return;
	}
	candidateWindow_->beginBatchUpdate();
	if (uiStyleLoader_.reloadIfChanged(false)) {
		candidateWindow_->setUiStyle(uiStyleLoader_.current());
	}
	candidateWindow_->setUseCursor(candUseCursor_);
	candidateWindow_->setCandPerRow(candPerRow_);
	candidateWindow_->setCandSpacing(candSpacing_);
	candidateWindow_->setBackgroundColor(candBackgroundColor_);
	candidateWindow_->setHighlightColor(candHighlightColor_);
	candidateWindow_->setTextColor(candTextColor_);
	candidateWindow_->setHighlightTextColor(candHighlightTextColor_);
	candidateWindow_->setCommentColor(candCommentColor_);
	candidateWindow_->setCommentHighlightColor(candCommentHighlightColor_);
	candidateWindow_->setPreeditText(effectiveInlinePreedit() ? L"" : candidatePreedit_);
	candidateWindow_->setPreeditCursor(effectiveInlinePreedit() ? 0 : candidatePreeditCursor_);
	candidateWindow_->measureLayout();
	candidateWindow_->endBatchUpdate();

	const bool wantVisible = showingCandidates_ && shouldShowCandidateWindowUI_ && candidateWindow_->isVisible();
	RECT curRc{};
	candidateWindow_->rect(&curRc);
	candidateWindow_->commitGeometryAndPaint(
		curRc.left, curRc.top,
		candidateWindow_->measuredWidth(),
		candidateWindow_->measuredHeight(),
		wantVisible,
		true);
	refreshCandidates();
}

void TextService::applyUiLessOverrideState() {
	shouldShowCandidateWindowUI_ = !effectiveUiLess();
	if (!tsfCandidateUiEnabled()) {
		destroyCandidateWindow();
		hideMessage();
		return;
	}
	if (candidateWindow_) {
		candidateWindow_->setPreeditText(effectiveInlinePreedit() ? L"" : candidatePreedit_);
		candidateWindow_->setPreeditCursor(effectiveInlinePreedit() ? 0 : candidatePreeditCursor_);
		candidateWindow_->Show((showingCandidates_ && shouldShowCandidateWindowUI_) ? TRUE : FALSE);
	}
	if (effectiveUiLess()) {
		hideMessage();
	}
	refreshCandidates();
}

bool TextService::ensureClientForCurrentProfile(const wchar_t* reason) {
	if (client_) {
		return true;
	}
	if (::IsEqualGUID(currentLangProfile_, GUID_NULL)) {
		logDebug(std::wstring(L"[ensureClient] no current profile reason=") + (reason ? reason : L"<null>"));
		return false;
	}
	try {
		logDebug(std::wstring(L"[ensureClient] creating lazy client reason=") + (reason ? reason : L"<null>") +
			L" profile=" + guidToString(currentLangProfile_));
		client_ = std::make_unique<Client>(this, currentLangProfile_);
		client_->onActivate();
		return client_ != nullptr;
	}
	catch (...) {
		logDebug(std::wstring(L"[ensureClient] caught exception reason=") + (reason ? reason : L"<null>"));
		closeClient();
		return false;
	}
}

void TextService::closeClient() {
	// deactive currently active language profile
	if (client_) {
		// disconnect from the server
		client_->onDeactivate();
		client_ = nullptr;
		// detroy UI resources
		hideMessage();
		destroyCandidateWindow();
	}
}

} // namespace Moqi
