#include <windows.h>
#include <dwmapi.h>
#include <propkey.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <uiautomation.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <iterator>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kAppName[]     = L"TaskbarUngroup";
constexpr wchar_t kWndClass[]    = L"TaskbarUngroupHiddenWnd";
constexpr wchar_t kRegKey[]      = L"Software\\TaskbarUngroup";
constexpr wchar_t kRunRegKey[]   = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kMutexName[]   = L"Local\\TaskbarUngroup_SingleInstance";

constexpr UINT WM_TRAYICON       = WM_APP + 1;
constexpr UINT kTrayIconId       = 1;

constexpr UINT_PTR kTimerSettle         = 1;
constexpr UINT_PTR kTimerSweep          = 2;
constexpr UINT_PTR kTimerExplorerReset  = 3;

constexpr UINT kSettleDelayMs           = 220;
constexpr UINT kSweepIntervalMs         = 2000;
constexpr UINT kExplorerResetDelayMs    = 700;
constexpr ULONGLONG kRetryCooldownMs    = 15000;

constexpr wchar_t kAumidPrefix[]        = L"TaskbarUngroup.";

enum MenuCmd : UINT {
    IDM_STATUS = 1000,
    IDM_ENABLED,
    IDM_SCOPE_ALL,
    IDM_SCOPE_BROWSERS,
    IDM_SORT_MONITORS,
    IDM_RESTORE_EXPLORER_ORDER,
    IDM_AUTOSTART,
    IDM_EXIT,
};

enum class ScopeMode : DWORD {
    AllApps      = 0,
    BrowsersOnly = 1,
};

struct Settings {
    bool enabled                = true;
    ScopeMode scope             = ScopeMode::AllApps;
    bool restoreOrderOnRestart  = true;
};

struct TrackedWindow {
    HWND hwnd                   = nullptr;
    DWORD pid                   = 0;
    std::wstring customAumid;
    bool hadOrigAumid           = false;
    std::wstring origAumid;
    uint64_t orderRank          = 0;
    bool applied                = false;
    ULONGLONG lastFailureTick   = 0;
};

struct AppState {
    HINSTANCE hInst             = nullptr;
    HWND hwnd                   = nullptr;
    HICON trayIcon              = nullptr;
    UINT wmTaskbarCreated       = 0;
    HWINEVENTHOOK hookShow      = nullptr;
    HWINEVENTHOOK hookDestroy   = nullptr;
    HWINEVENTHOOK hookFg        = nullptr;

    Settings settings;
    uint64_t nextOrderRank      = 1;

    ComPtr<ITaskbarList3> taskbarList;
    ComPtr<IUIAutomation> uia;

    std::unordered_map<HWND, TrackedWindow> tracked;
    std::unordered_map<HWND, ULONGLONG> pendingSettle;
    std::unordered_set<HWND> cleanedGhosts;
    bool sweepInProgress        = false;
    bool uiaTickToggle          = false;
};

AppState g_app;

std::wstring ToLower(std::wstring s) {
    for (wchar_t& ch : s) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return s;
}

std::wstring GetWindowClass(HWND hwnd) {
    wchar_t buf[128] = {};
    int len = GetClassNameW(hwnd, buf, static_cast<int>(std::size(buf)));
    return len > 0 ? std::wstring(buf, static_cast<size_t>(len)) : std::wstring();
}

std::wstring GetWindowTitle(HWND hwnd) {
    int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring title(static_cast<size_t>(len) + 1, L'\0');
    int copied = GetWindowTextW(hwnd, title.data(), len + 1);
    if (copied <= 0) return {};
    title.resize(static_cast<size_t>(copied));
    return title;
}

std::wstring GetProcessExeName(DWORD pid) {
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return {};
    wchar_t path[MAX_PATH * 2] = {};
    DWORD sz = static_cast<DWORD>(std::size(path));
    std::wstring name;
    if (QueryFullProcessImageNameW(proc, 0, path, &sz)) {
        std::wstring full(path, sz);
        size_t pos = full.find_last_of(L"\\/");
        name = ToLower(pos == std::wstring::npos ? full : full.substr(pos + 1));
    }
    CloseHandle(proc);
    return name;
}

bool IsBrowserExe(const std::wstring& exeLower) {
    static const wchar_t* const kBrowsers[] = {
        L"firefox.exe", L"librewolf.exe", L"waterfox.exe", L"floorp.exe", L"zen.exe",
        L"chrome.exe",  L"msedge.exe",    L"brave.exe",    L"vivaldi.exe",
        L"opera.exe",   L"opera_gx.exe",  L"thorium.exe",  L"chromium.exe", L"arc.exe",
    };
    for (const wchar_t* b : kBrowsers) {
        if (exeLower == b) return true;
    }
    return false;
}

bool IsIgnoredWindowClass(const std::wstring& cls) {
    static const wchar_t* const kIgnored[] = {
        L"Shell_TrayWnd",
        L"Shell_SecondaryTrayWnd",
        L"Progman",
        L"WorkerW",
        L"ApplicationFrameWindow",
        L"Windows.UI.Core.CoreWindow",
        L"DummyDWMListenerWindow",
        L"EdgeUiInputWndClass",
        L"EdgeUiInputTopWndClass",
        L"TaskbarUngroupHiddenWnd",
        L"Xaml_WindowedPopupClass",
        L"Chrome_RenderWidgetHostHWND",
        L"Intermediate D3D Window",
    };
    for (const wchar_t* ig : kIgnored) {
        if (cls == ig) return true;
    }
    return false;
}

DWORD GetWindowCloakedFlags(HWND hwnd) {
    DWORD cloaked = 0;
    HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    return SUCCEEDED(hr) ? cloaked : 0;
}

bool IsWindowFullscreen(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;

    std::wstring cls = GetWindowClass(hwnd);
    if (cls == L"Progman" || cls == L"WorkerW" ||
        cls == L"Shell_TrayWnd" || cls == L"Shell_SecondaryTrayWnd") {
        return false;
    }

    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return false;
    HMONITOR hmon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hmon, &mi)) return false;

    bool coversMonitor = rc.left <= mi.rcMonitor.left &&
                         rc.top <= mi.rcMonitor.top &&
                         rc.right >= mi.rcMonitor.right &&
                         rc.bottom >= mi.rcMonitor.bottom;
    if (!coversMonitor) return false;

    // Maximized normal windows on a taskbar-less secondary monitor also cover rcMonitor.
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if (IsZoomed(hwnd) && (style & WS_CAPTION) == WS_CAPTION) {
        return false;
    }
    return true;
}

bool IsUserInFullscreenApp() {
    QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&quns))) {
        if (quns == QUNS_BUSY ||
            quns == QUNS_RUNNING_D3D_FULL_SCREEN ||
            quns == QUNS_PRESENTATION_MODE) {
            return true;
        }
    }
    return IsWindowFullscreen(GetForegroundWindow());
}

bool IsTaskbarCandidateWindow(HWND hwnd, ScopeMode scope, bool alreadyTracked) {
    if (!hwnd || !IsWindow(hwnd)) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return false;

    if (!IsWindowVisible(hwnd)) return false;

    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if (style & WS_CHILD) return false;
    if (GetAncestor(hwnd, GA_ROOT) != hwnd || GetParent(hwnd) != nullptr) return false;

    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    bool isAppWindow = (exStyle & WS_EX_APPWINDOW) != 0;
    if ((exStyle & WS_EX_TOOLWINDOW) && !isAppWindow) return false;
    if ((exStyle & WS_EX_NOACTIVATE) && !isAppWindow) return false;

    HWND owner = GetWindow(hwnd, GW_OWNER);
    if (owner != nullptr && !isAppWindow) return false;

    DWORD cloaked = GetWindowCloakedFlags(hwnd);
    if ((cloaked & ~DWM_CLOAKED_SHELL) != 0) return false;
    // Allow already-tracked windows to remain tracked across virtual-desktop cloaking.
    if (!alreadyTracked && cloaked != 0) return false;

    if (!IsIconic(hwnd)) {
        RECT rc{};
        if (GetWindowRect(hwnd, &rc)) {
            if ((rc.right - rc.left) <= 2 || (rc.bottom - rc.top) <= 2) return false;
        }
    }

    std::wstring cls = GetWindowClass(hwnd);
    if (cls.empty() || IsIgnoredWindowClass(cls)) return false;

    std::wstring title = GetWindowTitle(hwnd);
    if (title == L"Chrome Legacy Window") return false;
    if (!alreadyTracked && title.empty()) return false;

    if (scope == ScopeMode::BrowsersOnly) {
        std::wstring exe = GetProcessExeName(pid);
        if (!IsBrowserExe(exe)) return false;
    }
    return true;
}

std::wstring MakeCustomAumid(DWORD pid, HWND hwnd) {
    wchar_t buf[96] = {};
    swprintf_s(buf, L"%s%lu.%llX",
        kAumidPrefix,
        static_cast<unsigned long>(pid),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)));
    return buf;
}

bool StartsWithPrefix(const std::wstring& s, const wchar_t* prefix) {
    size_t plen = wcslen(prefix);
    return s.size() >= plen && s.compare(0, plen, prefix) == 0;
}

HRESULT ReadWindowAumid(HWND hwnd, bool& hasValue, std::wstring& outValue) {
    hasValue = false;
    outValue.clear();

    ComPtr<IPropertyStore> store;
    HRESULT hr = SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&store));
    if (FAILED(hr) || !store) return hr;

    PROPVARIANT pv;
    PropVariantInit(&pv);
    hr = store->GetValue(PKEY_AppUserModel_ID, &pv);
    if (SUCCEEDED(hr)) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
            hasValue = true;
            outValue = pv.pwszVal;
        } else if (pv.vt == VT_BSTR && pv.bstrVal != nullptr) {
            hasValue = true;
            outValue = pv.bstrVal;
        }
    }
    PropVariantClear(&pv);
    return hr;
}

HRESULT WriteWindowAumid(HWND hwnd, const std::wstring* valueOrNull) {
    ComPtr<IPropertyStore> store;
    HRESULT hr = SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&store));
    if (FAILED(hr) || !store) return hr;

    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (valueOrNull != nullptr && !valueOrNull->empty()) {
        hr = InitPropVariantFromString(valueOrNull->c_str(), &pv);
        if (FAILED(hr)) {
            PropVariantClear(&pv);
            return hr;
        }
    }
    hr = store->SetValue(PKEY_AppUserModel_ID, pv);
    PropVariantClear(&pv);
    if (FAILED(hr)) return hr;

    return store->Commit();
}

void RefreshTaskbarButton(HWND hwnd) {
    if (!g_app.taskbarList || !IsWindow(hwnd)) return;
    g_app.taskbarList->DeleteTab(hwnd);
    g_app.taskbarList->AddTab(hwnd);
    if (GetForegroundWindow() == hwnd) {
        g_app.taskbarList->ActivateTab(hwnd);
    }
}

void ApplyUngroupToWindow(HWND hwnd, bool forceRefreshTab) {
    if (!g_app.settings.enabled) return;
    if (!forceRefreshTab && (IsUserInFullscreenApp() || IsWindowFullscreen(hwnd))) return;

    auto it = g_app.tracked.find(hwnd);
    bool alreadyTracked = (it != g_app.tracked.end());
    if (!IsTaskbarCandidateWindow(hwnd, g_app.settings.scope, alreadyTracked)) return;

    ULONGLONG now = GetTickCount64();
    if (alreadyTracked && it->second.lastFailureTick != 0 &&
        (now - it->second.lastFailureTick) < kRetryCooldownMs) {
        return;
    }

    if (!alreadyTracked) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        TrackedWindow tw;
        tw.hwnd = hwnd;
        tw.pid = pid;
        tw.customAumid = MakeCustomAumid(pid, hwnd);
        tw.orderRank = g_app.nextOrderRank++;
        auto [insertedIt, ok] = g_app.tracked.emplace(hwnd, std::move(tw));
        (void)ok;
        it = insertedIt;
    }

    TrackedWindow& tw = it->second;

    bool hasCur = false;
    std::wstring curAumid;
    HRESULT hr = ReadWindowAumid(hwnd, hasCur, curAumid);
    if (FAILED(hr)) {
        tw.lastFailureTick = now;
        return;
    }

    if (!tw.applied && !StartsWithPrefix(curAumid, kAumidPrefix)) {
        tw.hadOrigAumid = hasCur;
        tw.origAumid = curAumid;
    }

    bool needsWrite = !(hasCur && curAumid == tw.customAumid);
    if (needsWrite) {
        hr = WriteWindowAumid(hwnd, &tw.customAumid);
        if (FAILED(hr)) {
            tw.lastFailureTick = now;
            return;
        }
    }

    tw.lastFailureTick = 0;
    if (needsWrite || forceRefreshTab || !tw.applied) {
        RefreshTaskbarButton(hwnd);
    }
    tw.applied = true;
}

void RestoreWindow(TrackedWindow& tw, bool keepOnTaskbar) {
    if (!tw.applied || !IsWindow(tw.hwnd)) return;
    const std::wstring* origPtr = tw.hadOrigAumid ? &tw.origAumid : nullptr;
    if (SUCCEEDED(WriteWindowAumid(tw.hwnd, origPtr))) {
        if (keepOnTaskbar) {
            RefreshTaskbarButton(tw.hwnd);
        } else if (g_app.taskbarList) {
            g_app.taskbarList->DeleteTab(tw.hwnd);
        }
    }
    tw.applied = false;
}

void RestoreAllTracked() {
    for (auto& [hwnd, tw] : g_app.tracked) {
        (void)hwnd;
        bool keep = IsTaskbarCandidateWindow(tw.hwnd, ScopeMode::AllApps, true);
        RestoreWindow(tw, keep);
    }
    g_app.tracked.clear();
    g_app.pendingSettle.clear();
}

void PruneInvalidWindows() {
    for (auto it = g_app.tracked.begin(); it != g_app.tracked.end();) {
        if (!IsWindow(it->first) ||
            !IsTaskbarCandidateWindow(it->first, g_app.settings.scope, true)) {
            if (IsWindow(it->first) && it->second.applied) {
                bool keep = IsTaskbarCandidateWindow(it->first, ScopeMode::AllApps, true);
                RestoreWindow(it->second, keep);
            }
            it = g_app.tracked.erase(it);
        } else {
            ++it;
        }
    }
}

bool IsLegacyChromeGhostWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    std::wstring cls = GetWindowClass(hwnd);
    if (cls == L"Chrome_RenderWidgetHostHWND") return true;
    std::wstring title = GetWindowTitle(hwnd);
    return title == L"Chrome Legacy Window";
}

void RemoveLegacyChromeGhostIfNeeded(HWND hwnd) {
    if (!g_app.taskbarList || !IsLegacyChromeGhostWindow(hwnd)) return;
    if (g_app.cleanedGhosts.count(hwnd)) return;
    g_app.cleanedGhosts.insert(hwnd);

    bool hasCur = false;
    std::wstring curAumid;
    if (SUCCEEDED(ReadWindowAumid(hwnd, hasCur, curAumid)) &&
        hasCur && StartsWithPrefix(curAumid, kAumidPrefix)) {
        WriteWindowAumid(hwnd, nullptr);
    }
    g_app.taskbarList->DeleteTab(hwnd);
}

void CleanupLegacyChromeGhostButtons() {
    if (!g_app.taskbarList) return;
    EnumWindows([](HWND hwnd, LPARAM) -> BOOL {
        RemoveLegacyChromeGhostIfNeeded(hwnd);
        EnumChildWindows(hwnd, [](HWND child, LPARAM) -> BOOL {
            RemoveLegacyChromeGhostIfNeeded(child);
            return TRUE;
        }, 0);
        return TRUE;
    }, 0);
}

void ScanAllWindows(bool forceRefreshTab) {
    if (g_app.sweepInProgress) return;
    if (!forceRefreshTab && IsUserInFullscreenApp()) return;
    g_app.sweepInProgress = true;

    PruneInvalidWindows();
    if (g_app.settings.enabled) {
        struct EnumCtx {
            bool forceRefresh;
        } ctx{forceRefreshTab};
        EnumWindows([](HWND hwnd, LPARAM lParam) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lParam);
            if (IsLegacyChromeGhostWindow(hwnd)) {
                RemoveLegacyChromeGhostIfNeeded(hwnd);
            } else {
                ApplyUngroupToWindow(hwnd, c->forceRefresh);
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
    }

    g_app.sweepInProgress = false;
}

void SnapshotTaskbarOrderViaUia() {
    if (!g_app.uia || g_app.tracked.size() < 2) return;

    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tray) return;

    ComPtr<IUIAutomationElement> root;
    if (FAILED(g_app.uia->ElementFromHandle(tray, &root)) || !root) return;

    VARIANT varCls;
    VariantInit(&varCls);
    varCls.vt = VT_BSTR;
    varCls.bstrVal = SysAllocString(L"Taskbar.TaskListButtonAutomationPeer");
    ComPtr<IUIAutomationCondition> cond;
    HRESULT hr = g_app.uia->CreatePropertyCondition(UIA_ClassNamePropertyId, varCls, &cond);
    VariantClear(&varCls);
    if (FAILED(hr) || !cond) return;

    ComPtr<IUIAutomationElementArray> elems;
    if (FAILED(root->FindAll(TreeScope_Descendants, cond.Get(), &elems)) || !elems) return;

    int count = 0;
    if (FAILED(elems->get_Length(&count)) || count <= 0) return;

    struct ButtonPos {
        LONG left;
        std::wstring name;
    };
    std::vector<ButtonPos> buttons;
    buttons.reserve(static_cast<size_t>(count));

    for (int i = 0; i < count; ++i) {
        ComPtr<IUIAutomationElement> el;
        if (FAILED(elems->GetElement(i, &el)) || !el) continue;
        RECT rc{};
        if (FAILED(el->get_CurrentBoundingRectangle(&rc)) || rc.right <= rc.left) continue;
        BSTR bName = nullptr;
        if (SUCCEEDED(el->get_CurrentName(&bName)) && bName) {
            std::wstring name(bName);
            SysFreeString(bName);
            if (!name.empty()) {
                buttons.push_back({rc.left, std::move(name)});
            }
        }
    }

    if (buttons.size() < 2) return;
    std::sort(buttons.begin(), buttons.end(), [](const ButtonPos& a, const ButtonPos& b) {
        return a.left < b.left;
    });

    // Map uniquely titled tracked windows so duplicate titles never get swapped falsely.
    std::unordered_map<std::wstring, int> titleCounts;
    std::unordered_map<std::wstring, HWND> uniqueTitleToHwnd;
    for (const auto& [hwnd, tw] : g_app.tracked) {
        if (!tw.applied || !IsWindow(hwnd)) continue;
        std::wstring title = GetWindowTitle(hwnd);
        if (title.empty()) continue;
        int& c = titleCounts[title];
        ++c;
        if (c == 1) {
            uniqueTitleToHwnd[title] = hwnd;
        } else {
            uniqueTitleToHwnd.erase(title);
        }
    }

    std::unordered_map<std::wstring, int> btnCounts;
    for (const auto& b : buttons) {
        ++btnCounts[b.name];
    }

    std::vector<HWND> matchedOrder;
    for (const auto& b : buttons) {
        if (btnCounts[b.name] != 1) continue;
        auto it = uniqueTitleToHwnd.find(b.name);
        if (it != uniqueTitleToHwnd.end()) {
            matchedOrder.push_back(it->second);
        }
    }

    if (matchedOrder.size() < 2) return;

    // Preserve the existing rank pool of matched windows and reassign in left-to-right order.
    std::vector<uint64_t> ranks;
    ranks.reserve(matchedOrder.size());
    for (HWND h : matchedOrder) {
        ranks.push_back(g_app.tracked[h].orderRank);
    }
    std::sort(ranks.begin(), ranks.end());

    for (size_t i = 0; i < matchedOrder.size(); ++i) {
        g_app.tracked[matchedOrder[i]].orderRank = ranks[i];
    }
}

void RebuildTaskbarInRankOrder() {
    if (!g_app.taskbarList || !g_app.settings.enabled) return;

    PruneInvalidWindows();

    std::vector<TrackedWindow*> ordered;
    ordered.reserve(g_app.tracked.size());
    for (auto& [hwnd, tw] : g_app.tracked) {
        if (IsWindow(hwnd)) ordered.push_back(&tw);
    }
    std::sort(ordered.begin(), ordered.end(), [](const TrackedWindow* a, const TrackedWindow* b) {
        return a->orderRank < b->orderRank;
    });

    HWND fg = GetForegroundWindow();
    for (TrackedWindow* tw : ordered) {
        WriteWindowAumid(tw->hwnd, &tw->customAumid);
        g_app.taskbarList->DeleteTab(tw->hwnd);
    }
    for (TrackedWindow* tw : ordered) {
        g_app.taskbarList->AddTab(tw->hwnd);
        tw->applied = true;
    }
    if (fg && g_app.tracked.count(fg)) {
        g_app.taskbarList->ActivateTab(fg);
    }
}

void SortWindowsByMonitorLeftToRight() {
    PruneInvalidWindows();
    if (g_app.tracked.empty()) return;

    struct SortItem {
        HWND hwnd;
        LONG monLeft;
        LONG monTop;
        LONG winLeft;
        uint64_t prevRank;
    };
    std::vector<SortItem> items;
    items.reserve(g_app.tracked.size());

    for (const auto& [hwnd, tw] : g_app.tracked) {
        if (!IsWindow(hwnd)) continue;
        RECT winRc{};
        GetWindowRect(hwnd, &winRc);
        HMONITOR hmon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hmon, &mi)) {
            items.push_back({hwnd, mi.rcMonitor.left, mi.rcMonitor.top, winRc.left, tw.orderRank});
        } else {
            items.push_back({hwnd, 0, 0, winRc.left, tw.orderRank});
        }
    }

    std::sort(items.begin(), items.end(), [](const SortItem& a, const SortItem& b) {
        if (a.monLeft != b.monLeft) return a.monLeft < b.monLeft;
        if (a.monTop != b.monTop) return a.monTop < b.monTop;
        if (a.winLeft != b.winLeft) return a.winLeft < b.winLeft;
        return a.prevRank < b.prevRank;
    });

    for (size_t i = 0; i < items.size(); ++i) {
        g_app.tracked[items[i].hwnd].orderRank = g_app.nextOrderRank++;
    }
    RebuildTaskbarInRankOrder();
}

void LoadSettings() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_READ, &key) != ERROR_SUCCESS) return;

    auto readDword = [&](const wchar_t* name, DWORD& outVal) {
        DWORD type = 0, sz = sizeof(DWORD);
        RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(&outVal), &sz);
    };

    DWORD val = 1;
    readDword(L"Enabled", val);
    g_app.settings.enabled = (val != 0);

    val = 0;
    readDword(L"Scope", val);
    g_app.settings.scope = (val == 1) ? ScopeMode::BrowsersOnly : ScopeMode::AllApps;

    val = 1;
    readDword(L"RestoreOrderOnRestart", val);
    g_app.settings.restoreOrderOnRestart = (val != 0);

    RegCloseKey(key);
}

void SaveSettings() {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    auto writeDword = [&](const wchar_t* name, DWORD val) {
        RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
    };
    writeDword(L"Enabled", g_app.settings.enabled ? 1u : 0u);
    writeDword(L"Scope", static_cast<DWORD>(g_app.settings.scope));
    writeDword(L"RestoreOrderOnRestart", g_app.settings.restoreOrderOnRestart ? 1u : 0u);
    RegCloseKey(key);
}

bool IsAutoStartEnabled() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegKey, 0, KEY_READ, &key) != ERROR_SUCCESS) return false;
    DWORD type = 0, sz = 0;
    LONG rc = RegQueryValueExW(key, kAppName, nullptr, &type, nullptr, &sz);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && sz > sizeof(wchar_t);
}

void SetAutoStartEnabled(bool enable) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    if (enable) {
        wchar_t exePath[MAX_PATH] = {};
        DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            std::wstring quoted = std::wstring(L"\"") + exePath + L"\"";
            RegSetValueExW(key, kAppName, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(quoted.c_str()),
                static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(key, kAppName);
    }
    RegCloseKey(key);
}

HICON CreateAppTrayIcon() {
    const int w = 32;
    const int h = 32;

    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = w;
    bi.bV5Height = -h; // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask  = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    HDC screenDc = GetDC(nullptr);
    uint32_t* pixels = nullptr;
    HBITMAP colorBmp = CreateDIBSection(screenDc, reinterpret_cast<BITMAPINFO*>(&bi),
        DIB_RGB_COLORS, reinterpret_cast<void**>(&pixels), nullptr, 0);
    ReleaseDC(nullptr, screenDc);
    if (!colorBmp || !pixels) return nullptr;

    std::fill_n(pixels, w * h, 0x00000000u);

    auto fillRect = [&](int x0, int y0, int x1, int y1, uint32_t argb) {
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                pixels[y * w + x] = argb;
            }
        }
    };

    // Dark rounded-look taskbar strip background + 3 separated colored window tiles
    fillRect(1, 5, 31, 27, 0xFF1F242Du);
    fillRect(2, 6, 30, 26, 0xFF2B323Eu);

    // Three distinct ungrouped button blocks
    fillRect(4,  10, 11, 22, 0xFF4CC2FFu);
    fillRect(13, 10, 20, 22, 0xFF6CCB5Fu);
    fillRect(22, 10, 28, 22, 0xFFFFB900u);

    // Subtle bottom active indicator bars
    fillRect(5,  23, 10, 25, 0xFFFFFFFFu);
    fillRect(14, 23, 19, 25, 0xFFA0AAB8u);
    fillRect(23, 23, 27, 25, 0xFFA0AAB8u);

    HBITMAP maskBmp = CreateBitmap(w, h, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = maskBmp;
    ii.hbmColor = colorBmp;
    HICON icon = CreateIconIndirect(&ii);

    DeleteObject(maskBmp);
    DeleteObject(colorBmp);
    return icon;
}

void AddOrUpdateTrayIcon(bool add) {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_app.hwnd;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_TRAYICON;
    nid.hIcon = g_app.trayIcon;
    swprintf_s(nid.szTip, L"%s (%s)", kAppName,
        g_app.settings.enabled ? L"Active" : L"Paused");
    Shell_NotifyIconW(add ? NIM_ADD : NIM_MODIFY, &nid);
}

void RemoveTrayIcon() {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_app.hwnd;
    nid.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

void ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    size_t activeCount = 0;
    for (const auto& [h, tw] : g_app.tracked) {
        if (tw.applied && IsWindow(h)) ++activeCount;
    }

    wchar_t statusBuf[96] = {};
    swprintf_s(statusBuf, L"TaskbarUngroup (%zu windows ungrouped)", activeCount);
    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, IDM_STATUS, statusBuf);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING | (g_app.settings.enabled ? MF_CHECKED : 0),
        IDM_ENABLED, L"Enable Ungrouping");

    HMENU scopeMenu = CreatePopupMenu();
    AppendMenuW(scopeMenu, MF_STRING | (g_app.settings.scope == ScopeMode::AllApps ? MF_CHECKED : 0),
        IDM_SCOPE_ALL, L"All Apps");
    AppendMenuW(scopeMenu, MF_STRING | (g_app.settings.scope == ScopeMode::BrowsersOnly ? MF_CHECKED : 0),
        IDM_SCOPE_BROWSERS, L"Browsers Only");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(scopeMenu), L"Scope");

    AppendMenuW(menu, MF_STRING | (g_app.settings.restoreOrderOnRestart ? MF_CHECKED : 0),
        IDM_RESTORE_EXPLORER_ORDER, L"Preserve Order on Explorer Restart");
    AppendMenuW(menu, MF_STRING | (g_app.settings.enabled ? 0 : MF_GRAYED),
        IDM_SORT_MONITORS, L"Sort Windows by Monitor (Left -> Right)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (IsAutoStartEnabled() ? MF_CHECKED : 0),
        IDM_AUTOSTART, L"Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit (Restore Grouping)");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(g_app.hwnd);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        pt.x, pt.y, 0, g_app.hwnd, nullptr);
    PostMessageW(g_app.hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
    case IDM_ENABLED:
        g_app.settings.enabled = !g_app.settings.enabled;
        SaveSettings();
        if (g_app.settings.enabled) {
            ScanAllWindows(false);
        } else {
            RestoreAllTracked();
        }
        AddOrUpdateTrayIcon(false);
        break;
    case IDM_SCOPE_ALL:
        if (g_app.settings.scope != ScopeMode::AllApps) {
            g_app.settings.scope = ScopeMode::AllApps;
            SaveSettings();
            if (g_app.settings.enabled) ScanAllWindows(false);
        }
        break;
    case IDM_SCOPE_BROWSERS:
        if (g_app.settings.scope != ScopeMode::BrowsersOnly) {
            g_app.settings.scope = ScopeMode::BrowsersOnly;
            SaveSettings();
            PruneInvalidWindows();
            if (g_app.settings.enabled) ScanAllWindows(false);
        }
        break;
    case IDM_RESTORE_EXPLORER_ORDER:
        g_app.settings.restoreOrderOnRestart = !g_app.settings.restoreOrderOnRestart;
        SaveSettings();
        break;
    case IDM_SORT_MONITORS:
        if (g_app.settings.enabled) SortWindowsByMonitorLeftToRight();
        break;
    case IDM_AUTOSTART:
        SetAutoStartEnabled(!IsAutoStartEnabled());
        break;
    case IDM_EXIT:
        DestroyWindow(g_app.hwnd);
        break;
    default:
        break;
    }
}

void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject,
                           LONG idChild, DWORD, DWORD) {
    if (!hwnd || idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;

    if (event == EVENT_OBJECT_DESTROY) {
        g_app.tracked.erase(hwnd);
        g_app.pendingSettle.erase(hwnd);
        g_app.cleanedGhosts.erase(hwnd);
        return;
    }

    if (!g_app.settings.enabled) return;

    if (event == EVENT_OBJECT_SHOW) {
        if (!IsWindowFullscreen(hwnd) &&
            IsTaskbarCandidateWindow(hwnd, g_app.settings.scope, g_app.tracked.count(hwnd) > 0)) {
            g_app.pendingSettle[hwnd] = GetTickCount64() + kSettleDelayMs;
            SetTimer(g_app.hwnd, kTimerSettle, 80, nullptr);
        }
    } else if (event == EVENT_SYSTEM_FOREGROUND) {
        if (!IsUserInFullscreenApp() && !IsWindowFullscreen(hwnd) &&
            !g_app.tracked.count(hwnd) &&
            IsTaskbarCandidateWindow(hwnd, g_app.settings.scope, false)) {
            ApplyUngroupToWindow(hwnd, false);
        }
    }
}

LRESULT CALLBACK HiddenWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == g_app.wmTaskbarCreated && g_app.wmTaskbarCreated != 0) {
        AddOrUpdateTrayIcon(true);
        if (g_app.settings.enabled) {
            SetTimer(hwnd, kTimerExplorerReset, kExplorerResetDelayMs, nullptr);
        }
        return 0;
    }

    switch (msg) {
    case WM_TRAYICON:
        if (lParam == WM_RBUTTONUP || lParam == WM_LBUTTONUP || lParam == WM_CONTEXTMENU) {
            ShowTrayMenu();
        }
        return 0;

    case WM_TIMER:
        if (wParam == kTimerSettle) {
            if (IsUserInFullscreenApp()) {
                KillTimer(hwnd, kTimerSettle);
                return 0;
            }
            ULONGLONG now = GetTickCount64();
            std::vector<HWND> ready;
            for (const auto& [h, due] : g_app.pendingSettle) {
                if (now >= due) ready.push_back(h);
            }
            for (HWND h : ready) {
                g_app.pendingSettle.erase(h);
                ApplyUngroupToWindow(h, false);
            }
            if (g_app.pendingSettle.empty()) {
                KillTimer(hwnd, kTimerSettle);
            }
        } else if (wParam == kTimerSweep) {
            if (g_app.settings.enabled && !IsUserInFullscreenApp()) {
                if (!g_app.pendingSettle.empty()) {
                    SetTimer(hwnd, kTimerSettle, 80, nullptr);
                }
                ScanAllWindows(false);
                g_app.uiaTickToggle = !g_app.uiaTickToggle;
                if (g_app.uiaTickToggle && g_app.settings.restoreOrderOnRestart) {
                    SnapshotTaskbarOrderViaUia();
                }
            }
        } else if (wParam == kTimerExplorerReset) {
            KillTimer(hwnd, kTimerExplorerReset);
            if (g_app.settings.enabled) {
                if (g_app.settings.restoreOrderOnRestart) {
                    RebuildTaskbarInRankOrder();
                }
                ScanAllWindows(false);
            }
        }
        return 0;

    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        if (wParam) {
            RestoreAllTracked();
            RemoveTrayIcon();
        }
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, kTimerSettle);
        KillTimer(hwnd, kTimerSweep);
        KillTimer(hwnd, kTimerExplorerReset);
        if (g_app.hookShow) UnhookWinEvent(g_app.hookShow);
        if (g_app.hookDestroy) UnhookWinEvent(g_app.hookDestroy);
        if (g_app.hookFg) UnhookWinEvent(g_app.hookFg);
        RestoreAllTracked();
        RemoveTrayIcon();
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    g_app.hInst = hInstance;
    LoadSettings();

    CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&g_app.taskbarList));
    if (g_app.taskbarList) {
        g_app.taskbarList->HrInit();
    }
    CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&g_app.uia));

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HiddenWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kWndClass;
    if (!RegisterClassExW(&wc)) {
        if (mutex) CloseHandle(mutex);
        CoUninitialize();
        return 1;
    }

    g_app.wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    // Top-level invisible window (not HWND_MESSAGE) so HWND_BROADCAST TaskbarCreated arrives.
    g_app.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kWndClass, kAppName, WS_POPUP,
        0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);
    if (!g_app.hwnd) {
        if (mutex) CloseHandle(mutex);
        CoUninitialize();
        return 1;
    }

    g_app.trayIcon = CreateAppTrayIcon();
    AddOrUpdateTrayIcon(true);

    g_app.hookShow = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr,
        WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    g_app.hookDestroy = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_DESTROY, nullptr,
        WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    g_app.hookFg = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
        WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    CleanupLegacyChromeGhostButtons();

    if (g_app.settings.enabled) {
        ScanAllWindows(false);
    }

    SetTimer(g_app.hwnd, kTimerSweep, kSweepIntervalMs, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_app.trayIcon) DestroyIcon(g_app.trayIcon);
    g_app.taskbarList.Reset();
    g_app.uia.Reset();
    CoUninitialize();
    if (mutex) CloseHandle(mutex);
    return static_cast<int>(msg.wParam);
}
