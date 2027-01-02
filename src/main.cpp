// Win32 GUI
#include "core.h"
#include "sync.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <wrl/client.h>

#include <algorithm>
#include <map>
#include <set>

using Microsoft::WRL::ComPtr;
using core::Status;
namespace fs = std::filesystem;

namespace {

constexpr UINT WM_APP_REFRESH = WM_APP + 1;
constexpr UINT WM_APP_SYNCSEL = WM_APP + 2;

enum Id : int {
    IdAddFiles = 100, IdAddFolder, IdClear, IdList, IdVideoLabel, IdVideo, IdAuto, IdOrder,
    IdLang, IdMove, IdCopy, IdStatus, IdUndo, IdRun, IdVideoList,
    IdSyncM1000, IdSyncM100, IdSyncM50, IdSyncP50, IdSyncP100, IdSyncP1000, IdSyncReset,
    IdSyncInput, IdSyncApply, IdSyncSave,
    IdBaseLabel, IdBase,
    IdTagLabel, IdTag,
    IdLast = IdTag
};

// core::languageSuffix가 알아보는 태그여야 다시 불러왔을 때 중복해서 붙지 않는다.
constexpr const wchar_t* kTags[] = {L".ko", L".kor", L".en", L".eng", L".ja", L".jpn",
                                    L".zh", L".chs", L".cht", L".es", L".fr", L".de"};

constexpr wchar_t kTitle[] = L"Subtitle Renamer";

struct WaitCursor {
    HCURSOR old;
    WaitCursor() : old(SetCursor(LoadCursorW(nullptr, IDC_WAIT))) {}
    ~WaitCursor() { SetCursor(old); }
};

// 실행 취소 단위. 이름 변경/복사 또는 싱크 저장 중 하나만 담긴다.
struct Batch {
    std::vector<core::Op> ops;
    std::vector<core::SyncEdit> edits;
};

// 창 배경에 직접 그리는 제목 있는 박스. 컨트롤로 만들면 안쪽 버튼과 겹쳐 크기를 조절할 때 깨져 보인다.
struct Box {
    RECT rc{};
    std::wstring title;
};

struct App {
    HWND wnd = nullptr;
    HWND videoList = nullptr, list = nullptr; // 왼쪽 영상, 오른쪽 자막
    HFONT font = nullptr;
    Box syncBox, renameBox;
    UINT dpi = 96;
    bool updating = false;       // 코드로 목록을 바꾸는 동안의 알림은 무시
    bool fittingColumns = false; // 코드로 열 너비를 바꾸는 동안의 알림은 무시
    bool resetColumns = true;    // 다음 layout()에서 열 너비를 처음 값으로 정한다
    int split[2] = {400, 500};   // 영상 목록 너비의 천분율 (영상 기준, 자막 기준)
    RECT splitRc{};              // 두 목록 사이의 끌 수 있는 영역
    std::map<HWND, std::vector<int>> columnWant; // 목록별로 사용자가 정한(또는 처음) 열 너비
    int dragOffset = -1;         // 끄는 중이면 splitRc 왼쪽에서 잡은 위치까지의 거리
    bool refreshPending = false; // 다중 체크 변경 시 refresh()를 한 번만 실행
    bool selPending = false;     // 다중 선택 변경 시 syncSelection()을 한 번만 실행
    std::vector<fs::path> videos;
    std::vector<core::VideoPlan> videoPlans; // 자막 기준일 때만 채워진다
    std::vector<core::Subtitle> subs;
    std::vector<Batch> history;
    std::set<int> highlightedVideos; // 현재 선택된 자막과 짝지어진 영상 인덱스 캐시
    // 이번 세션에서 원본 유지 모드로 복사한 (from, to) 키. 복사 직후 빨간 오류로 보이지 않게 구분한다.
    std::set<std::pair<std::wstring, std::wstring>> copiedTargets;
} app;

int px(int v) { return MulDiv(v, static_cast<int>(app.dpi), 96); }
HWND item(int id) { return GetDlgItem(app.wnd, id); }

void setTitle(Box& box, const std::wstring& title) {
    if (box.title == title) return;
    box.title = title;
    const RECT line{box.rc.left, box.rc.top, box.rc.right, box.rc.top + px(20)};
    InvalidateRect(app.wnd, &line, TRUE);
}

void drawBox(HDC dc, const Box& box) {
    const HGDIOBJ oldFont = SelectObject(dc, app.font);
    RECT text{box.rc.left + px(9), box.rc.top, box.rc.right, box.rc.top};
    DrawTextW(dc, box.title.c_str(), -1, &text, DT_SINGLELINE | DT_NOPREFIX | DT_CALCRECT);
    RECT frame = box.rc;
    frame.top += (text.bottom - text.top) / 2;
    const int saved = SaveDC(dc);
    ExcludeClipRect(dc, text.left - px(2), text.top, text.right + px(2), text.bottom); // 제목 뒤로는 선을 긋지 않는다.
    if (const HTHEME theme = OpenThemeData(app.wnd, L"BUTTON")) {
        DrawThemeBackground(theme, dc, BP_GROUPBOX, GBS_NORMAL, &frame, nullptr);
        CloseThemeData(theme);
    } else {
        DrawEdge(dc, &frame, EDGE_ETCHED, BF_RECT);
    }
    RestoreDC(dc, saved);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(COLOR_BTNTEXT));
    DrawTextW(dc, box.title.c_str(), -1, &text, DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, oldFont);
}

// 포커스가 있는 컨트롤을 그냥 비활성화하면 포커스가 사라져 단축키가 듣지 않으므로 목록으로 옮긴다.
void enable(int id, bool on) {
    if (!on && GetFocus() == item(id)) SetFocus(app.list);
    EnableWindow(item(id), on);
}
bool checked(int id) { return Button_GetCheck(item(id)) == BST_CHECKED; }

// 켜져 있으면 자막 이름에 맞춰 영상 이름을 바꾼다.
bool subtitleBased() { return ComboBox_GetCurSel(item(IdBase)) == 1; }

// 자막을 어떻게 바꿀지에 대한 옵션이므로 자막 기준에서는 적용되지 않는다.
core::Options options() {
    if (subtitleBased()) return {};
    const int tag = ComboBox_GetCurSel(item(IdTag)); // 0번은 "안 함"
    return {checked(IdLang), checked(IdMove), checked(IdCopy), tag > 0 ? kTags[tag - 1] : L""};
}

// 설정은 HKCU\Software\SubtitleRenamer에 저장한다.
constexpr wchar_t kRegKey[] = L"Software\\SubtitleRenamer";

void saveNumber(const wchar_t* name, DWORD value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, name, REG_DWORD, &value, sizeof(value));
}

DWORD loadNumber(const wchar_t* name, DWORD fallback) {
    DWORD value = 0, size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, kRegKey, name, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS
               ? value : fallback;
}

void saveSettings() {
    // 자막 기준이어도 잠긴 옵션의 값까지 저장하기 위해 options() 대신 컨트롤을 직접 읽는다.
    saveNumber(L"SubtitleBased", subtitleBased());
    saveNumber(L"KeepLanguage", checked(IdLang));
    saveNumber(L"ToVideoFolder", checked(IdMove));
    saveNumber(L"CopyOnly", checked(IdCopy));
    saveNumber(L"SplitVideoBased", app.split[0]);
    saveNumber(L"SplitSubtitleBased", app.split[1]);
    const int tag = ComboBox_GetCurSel(item(IdTag));
    const std::wstring text = tag > 0 ? kTags[tag - 1] : L"";
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, L"AddLanguage", REG_SZ, text.c_str(),
                    static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
    WINDOWPLACEMENT wp{sizeof(wp)};
    if (GetWindowPlacement(app.wnd, &wp))
        RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, L"Window", REG_BINARY, &wp, sizeof(wp));
}

void loadOptions() {
    ComboBox_SetCurSel(item(IdBase), loadNumber(L"SubtitleBased", 0) ? 1 : 0);
    Button_SetCheck(item(IdLang), loadNumber(L"KeepLanguage", 1) ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(item(IdMove), loadNumber(L"ToVideoFolder", 0) ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(item(IdCopy), loadNumber(L"CopyOnly", 0) ? BST_CHECKED : BST_UNCHECKED);
    app.split[0] = std::clamp(static_cast<int>(loadNumber(L"SplitVideoBased", 400)), 100, 900);
    app.split[1] = std::clamp(static_cast<int>(loadNumber(L"SplitSubtitleBased", 500)), 100, 900);
    wchar_t text[16] = L"";
    DWORD size = sizeof(text);
    int tag = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kRegKey, L"AddLanguage", RRF_RT_REG_SZ, nullptr, text, &size) == ERROR_SUCCESS)
        for (int i = 0; i < static_cast<int>(std::size(kTags)); ++i)
            if (std::wstring(text) == kTags[i]) tag = i + 1;
    ComboBox_SetCurSel(item(IdTag), tag);
}

// 저장된 크기와 위치로 창을 띄운다. 저장된 값이 없으면 false
bool showAtSavedPlace() {
    WINDOWPLACEMENT wp{};
    DWORD size = sizeof(wp);
    if (RegGetValueW(HKEY_CURRENT_USER, kRegKey, L"Window", RRF_RT_REG_BINARY, nullptr, &wp, &size) != ERROR_SUCCESS ||
        size != sizeof(wp) || wp.length != sizeof(wp))
        return false;
    // 모니터 구성이 바뀌어 창이 화면 밖에 놓이게 되면 기본 위치를 쓴다.
    if (!MonitorFromRect(&wp.rcNormalPosition, MONITOR_DEFAULTTONULL)) return false;
    const bool maximized = wp.showCmd == SW_SHOWMAXIMIZED ||
                           (wp.showCmd == SW_SHOWMINIMIZED && (wp.flags & WPF_RESTORETOMAXIMIZED));
    wp.showCmd = maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    wp.flags = 0;
    return SetWindowPlacement(app.wnd, &wp) != 0;
}

const wchar_t* statusText(Status s) {
    switch (s) {
    case Status::Ready: return L"변경 예정";
    case Status::Same: return L"이미 일치";
    case Status::NoMatch: return L"영상 없음";
    case Status::Ambiguous: return L"후보 여러 개 - 직접 지정";
    case Status::Conflict: return L"새 이름 중복";
    case Status::Exists: return L"같은 이름의 파일 있음";
    case Status::Excluded: return L"제외";
    case Status::Source: return L"기준 자막";
    case Status::Mismatch: return L"자막 이름이 서로 다름";
    }
    return L"";
}

bool isProblem(Status s) {
    return s == Status::NoMatch || s == Status::Ambiguous || s == Status::Conflict || s == Status::Exists ||
           s == Status::Mismatch;
}

bool isJustCopied(const core::Subtitle& s, bool bySub, bool copyMode) {
    return !bySub && copyMode && s.status == Status::Exists && !s.target.empty() &&
           app.copiedTargets.count({core::pathKey(s.path), core::pathKey(s.target)}) > 0;
}

std::vector<int> selection(HWND list) {
    std::vector<int> r;
    for (int i = -1; (i = ListView_GetNextItem(list, i, LVNI_SELECTED)) >= 0;) r.push_back(i);
    return r;
}

void setCell(HWND list, int row, int col, const std::wstring& text) {
    ListView_SetItemText(list, row, col, const_cast<wchar_t*>(text.c_str()));
}

std::wstring syncText(const core::Subtitle& s, bool copyMode) {
    if (!core::canShift(s.path)) return L"미지원";
    if (!s.shiftMs) return L"0";
    wchar_t buf[32];
    swprintf_s(buf, s.shiftMs % 10 != 0 ? L"%+.3f초" : L"%+.2f초", s.shiftMs / 1000.0);
    std::wstring out = buf;
    if (copyMode && s.enabled && s.status != Status::Ready) out += L" (미적용)";
    return out;
}

// 싱크 버튼이 적용될 행: 선택한 자막, 선택이 없으면 체크된 자막 전체
std::vector<int> syncTargets() {
    auto rows = selection(app.list);
    if (rows.empty())
        for (int i = 0; i < static_cast<int>(app.subs.size()); ++i)
            if (app.subs[i].enabled) rows.push_back(i);
    rows.erase(std::remove_if(rows.begin(), rows.end(),
                              [](int i) { return !core::canShift(app.subs[i].path); }), rows.end());
    return rows;
}

int pendingSync() {
    return static_cast<int>(std::count_if(app.subs.begin(), app.subs.end(),
                                          [](auto& s) { return s.enabled && s.shiftMs; }));
}

int unappliedCopySync() {
    return static_cast<int>(std::count_if(app.subs.begin(), app.subs.end(),
                                          [](auto& s) { return s.enabled && s.shiftMs && s.status != Status::Ready; }));
}

// 자막 머리글의 체크박스. 모든 자막이 체크된 경우에만 켜진다.
bool allEnabled() {
    return !app.subs.empty() &&
           std::all_of(app.subs.begin(), app.subs.end(), [](auto& s) { return s.enabled; });
}

void syncHeaderCheck() {
    const HWND header = ListView_GetHeader(app.list);
    HDITEMW h{};
    h.mask = HDI_FORMAT;
    Header_GetItem(header, 0, &h);
    h.fmt |= HDF_CHECKBOX;
    h.fmt = allEnabled() ? h.fmt | HDF_CHECKED : h.fmt & ~HDF_CHECKED;
    Header_SetItem(header, 0, &h);
}

// 선택한 자막에 맞춰 영상 지정 콤보와 영상 목록의 강조 표시를 갱신한다.
void syncSelection() {
    const auto sel = selection(app.list);
    const bool on = !sel.empty() && !app.videos.empty();
    enable(IdVideo, on);
    enable(IdAuto, on);
    app.highlightedVideos.clear();
    int v = sel.empty() ? -2 : app.subs[sel[0]].video;
    for (int i : sel) {
        if (app.subs[i].video >= 0) app.highlightedVideos.insert(app.subs[i].video);
        if (app.subs[i].video != v) v = -2;
    }
    ComboBox_SetCurSel(item(IdVideo), v == -2 ? -1 : v + 1); // 0번은 "(지정 안 함)"
    const auto targets = syncTargets();
    setTitle(app.syncBox, L"싱크 매치 (" + std::to_wstring(targets.size()) + L"개 선택됨)");
    for (int id = IdSyncM1000; id <= IdSyncApply; ++id) enable(id, !targets.empty());
    if (v >= 0) ListView_EnsureVisible(app.videoList, v, FALSE);
    InvalidateRect(app.videoList, nullptr, FALSE);
}

void fillVideoCombo() {
    const HWND combo = item(IdVideo);
    ComboBox_ResetContent(combo);
    ComboBox_AddString(combo, L"(지정 안 함)");
    for (const auto& v : app.videos) ComboBox_AddString(combo, v.filename().c_str());
}

// 변경 계획을 다시 계산해 각 행과 요약을 갱신한다.
void refresh() {
    const bool bySub = subtitleBased();
    const auto opt = options();
    app.videoPlans.clear();
    if (bySub) app.videoPlans = core::planVideos(app.videos, app.subs);
    else core::plan(app.videos, app.subs, opt);
    app.updating = true;
    int ready = 0, problem = 0;
    std::vector<int> count(app.videos.size());
    for (int i = 0; i < static_cast<int>(app.subs.size()); ++i) {
        const auto& s = app.subs[i];
        const bool copied = isJustCopied(s, bySub, opt.copy);
        ready += s.status == Status::Ready;
        // 이름이 서로 다른 자막은 영상 쪽에서 한 번만 센다.
        problem += s.enabled && !copied && isProblem(s.status) && s.status != Status::Mismatch;
        if (s.video >= 0) ++count[s.video];
        setCell(app.list, i, 0, s.path.filename().wstring());
        setCell(app.list, i, 1, !bySub ? s.target.filename().wstring()
                              : s.video < 0 ? L"" : app.videos[s.video].filename().wstring());
        setCell(app.list, i, 2, syncText(s, opt.copy));
        setCell(app.list, i, 3, copied ? L"복사 완료" : statusText(s.status));
        ListView_SetCheckState(app.list, i, s.enabled);
    }
    for (int i = 0; i < static_cast<int>(app.videos.size()); ++i) {
        setCell(app.videoList, i, 0, app.videos[i].filename().wstring());
        if (bySub) {
            const auto& p = app.videoPlans[i];
            ready += p.status == Status::Ready;
            problem += p.status != Status::NoMatch && isProblem(p.status);
            setCell(app.videoList, i, 1, p.target.filename().wstring());
            setCell(app.videoList, i, 2, p.status == Status::NoMatch ? L"자막 없음" : statusText(p.status));
        } else {
            setCell(app.videoList, i, 1, count[i] ? std::to_wstring(count[i]) + L"개" : L"없음");
        }
    }
    app.updating = false;
    InvalidateRect(app.list, nullptr, FALSE);

    std::wstring text;
    if (app.videos.empty() && app.subs.empty()) {
        text = L"※ 영상과 자막 파일 또는 폴더를 이 창에 끌어다 놓으세요.";
    } else {
        text = L"영상 " + std::to_wstring(app.videos.size()) + L"개 (자막 없음 " +
               std::to_wstring(std::count(count.begin(), count.end(), 0)) + L")  |  자막 " +
               std::to_wstring(app.subs.size()) + L"개  |  변경 예정 " + std::to_wstring(ready) +
               L"  |  확인 필요 " + std::to_wstring(problem);
        if (opt.copy) {
            const int unapplied = unappliedCopySync();
            if (unapplied > 0)
                text += L"  |  미적용 싱크 " + std::to_wstring(unapplied) + L"개 (원본 유지 해제 시 저장 가능)";
        }
    }
    SetWindowTextW(item(IdStatus), text.c_str());
    setTitle(app.renameBox, bySub ? L"영상 이름 변경" : L"자막 이름 변경");
    SetWindowTextW(item(IdRun), opt.copy ? L"새 이름으로 복사" : bySub ? L"영상 이름 변경" : L"자막 이름 변경");
    for (int id : {IdLang, IdMove, IdCopy, IdTagLabel, IdTag}) enable(id, !bySub);
    // 원본 유지 모드에서는 원본을 고치지 않고 복사본에만 싱크를 적용한다.
    SetWindowTextW(item(IdSyncSave), opt.copy ? L"복사본에 적용됨" : L"싱크 저장");
    enable(IdSyncSave, !opt.copy && pendingSync() > 0);
    enable(IdRun, ready > 0);
    enable(IdUndo, !app.history.empty());
    enable(IdOrder, !app.videos.empty() && !app.subs.empty());
    syncHeaderCheck();
    syncSelection();
}

void scheduleRefresh() {
    if (!app.refreshPending) {
        app.refreshPending = true;
        PostMessageW(app.wnd, WM_APP_REFRESH, 0, 0);
    }
}

void scheduleSyncSelection() {
    if (!app.selPending) {
        app.selPending = true;
        PostMessageW(app.wnd, WM_APP_SYNCSEL, 0, 0);
    }
}

int columnCount(HWND list) { return Header_GetItemCount(ListView_GetHeader(list)); }

// 머리글 글자와 체크박스가 가려지지 않는 최소 너비
int columnMin(HWND list, int col) {
    const HWND header = ListView_GetHeader(list);
    wchar_t text[64] = L"";
    HDITEMW h{};
    h.mask = HDI_TEXT | HDI_FORMAT;
    h.pszText = text;
    h.cchTextMax = static_cast<int>(std::size(text));
    Header_GetItem(header, col, &h);
    SIZE size{};
    const HDC dc = GetDC(header);
    const HGDIOBJ old = SelectObject(dc, GetWindowFont(header));
    GetTextExtentPoint32W(dc, text, lstrlenW(text), &size);
    SelectObject(dc, old);
    ReleaseDC(header, dc);
    int w = size.cx + px(20);
    if (h.fmt & HDF_CHECKBOX) w += GetSystemMetricsForDpi(SM_CXMENUCHECK, app.dpi) + px(8);
    return std::max(w, px(40));
}

// 마지막 열을 제외한 열 너비의 합을 뺀, 마지막 열이 채워야 할 너비
int fillWidth(HWND list) {
    RECT rc;
    GetClientRect(list, &rc);
    int rest = rc.right;
    for (int i = 0; i + 1 < columnCount(list); ++i) rest -= ListView_GetColumnWidth(list, i);
    return rest;
}

std::vector<int> columnWidths(HWND list) {
    std::vector<int> w(columnCount(list));
    for (int i = 0; i < static_cast<int>(w.size()); ++i) w[i] = ListView_GetColumnWidth(list, i);
    return w;
}

// 사용자가 정한 너비에서 출발해, 목록 너비와의 차이를 grow 열에 나눠 주고 남는 것은 마지막 열이 채운다.
// 늘 사용자가 정한 너비에서 다시 계산하므로 창을 좁혔다 넓혀도 열 너비가 원래대로 돌아온다.
// 마지막 열이 늘 오른쪽 끝까지 닿아, 그 뒤에 빈 머리글과 구분선이 생기지 않는다.
void fitColumns(HWND list, std::initializer_list<int> grow = {}) {
    const int n = columnCount(list);
    if (n == 0) return;
    auto& want = app.columnWant[list];
    if (static_cast<int>(want.size()) != n) want = columnWidths(list);
    std::vector<int> w = want, minW(n);
    for (int i = 0; i < n; ++i) minW[i] = columnMin(list, i);
    RECT rc;
    GetClientRect(list, &rc);
    int diff = rc.right;
    for (int x : w) diff -= x;
    auto give = [&](int c, int share) {
        const int width = std::max(minW[c], w[c] + share);
        diff -= width - w[c];
        w[c] = width;
    };
    int left = static_cast<int>(std::count_if(grow.begin(), grow.end(), [n](int c) { return c < n - 1; }));
    for (int c : grow)
        if (c < n - 1) give(c, diff / left--);
    give(n - 1, diff);
    for (int c = 0; c < n - 1 && diff < 0; ++c) give(c, diff); // 그래도 넘치면 나머지 열도 최소 너비까지 줄인다
    app.fittingColumns = true;
    for (int c = 0; c < n; ++c)
        if (ListView_GetColumnWidth(list, c) != w[c]) ListView_SetColumnWidth(list, c, w[c]);
    app.fittingColumns = false;
}

// 목록마다 남는 폭을 나눠 받는 열(이름 열)을 정해 맞춘다. 창 크기와 파일 구성이 바뀔 때 같은 규칙을 쓴다.
void fitList(HWND list) {
    if (list == app.list || subtitleBased()) fitColumns(list, {0, 1});
    else fitColumns(list, {0});
}

// 파일 구성이 바뀌었을 때 행과 콤보를 새로 만든다.
void rebuild() {
    app.updating = true;
    const std::pair<HWND, size_t> lists[] = {{app.videoList, app.videos.size()}, {app.list, app.subs.size()}};
    for (auto [list, rows] : lists) {
        SendMessageW(list, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(list);
        for (int i = 0; i < static_cast<int>(rows); ++i) {
            LVITEMW it{};
            it.iItem = i;
            ListView_InsertItem(list, &it);
        }
    }
    fillVideoCombo();
    app.updating = false;
    refresh();
    for (auto [list, rows] : lists) {
        fitList(list); // 세로 스크롤 막대가 생기거나 없어지면 목록 안쪽 너비가 바뀐다
        SendMessageW(list, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(list, nullptr, TRUE);
    }
}

void addPaths(const std::vector<fs::path>& paths) {
    WaitCursor wait;
    std::set<std::wstring> known;
    for (const auto& v : app.videos) known.insert(core::pathKey(v));
    for (const auto& s : app.subs) known.insert(core::pathKey(s.path));

    // 영상 목록을 정렬하면 인덱스가 바뀌므로 직접 지정한 짝을 경로로 기억해 둔다.
    std::vector<fs::path> manual(app.subs.size());
    for (size_t i = 0; i < app.subs.size(); ++i)
        if (app.subs[i].manual && app.subs[i].video >= 0) manual[i] = app.videos[app.subs[i].video];

    std::vector<core::Subtitle> added;
    auto add = [&](const fs::path& p) {
        const auto type = core::classify(p);
        if (type == core::FileType::Other || !known.insert(core::pathKey(p)).second) return;
        if (type == core::FileType::Video) {
            app.videos.push_back(p);
        } else {
            core::Subtitle s;
            s.path = p;
            added.push_back(s);
        }
    };
    for (const auto& raw : paths) {
        std::error_code ec;
        const auto p = fs::absolute(raw, ec);
        if (ec) continue;
        for (const auto& f : core::collectMedia(p)) add(f);
    }

    auto byName = [](const fs::path& a, const fs::path& b) { return core::naturalLess(a.wstring(), b.wstring()); };
    std::sort(app.videos.begin(), app.videos.end(), byName);
    for (size_t i = 0; i < app.subs.size(); ++i)
        if (!manual[i].empty())
            app.subs[i].video = static_cast<int>(
                std::find(app.videos.begin(), app.videos.end(), manual[i]) - app.videos.begin());
    app.subs.insert(app.subs.end(), added.begin(), added.end());
    std::sort(app.subs.begin(), app.subs.end(), [&](auto& a, auto& b) { return byName(a.path, b.path); });

    core::autoMatch(app.videos, app.subs);
    rebuild();
}

void browse(bool folder) {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
    FILEOPENDIALOGOPTIONS o{};
    dlg->GetOptions(&o);
    dlg->SetOptions(o | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : 0));
    if (!folder) {
        static constexpr COMDLG_FILTERSPEC filters[] = {
            {L"영상 및 자막 파일",
             L"*.mkv;*.mp4;*.avi;*.mov;*.wmv;*.m4v;*.ts;*.m2ts;*.webm;*.flv;*.mpg;*.mpeg;*.tp;*.ogm;*.rmvb;"
             L"*.srt;*.smi;*.ass;*.ssa;*.sub;*.idx;*.vtt;*.sup;*.ttml"},
            {L"영상 파일",
             L"*.mkv;*.mp4;*.avi;*.mov;*.wmv;*.m4v;*.ts;*.m2ts;*.webm;*.flv;*.mpg;*.mpeg;*.tp;*.ogm;*.rmvb"},
            {L"자막 파일", L"*.srt;*.smi;*.ass;*.ssa;*.sub;*.idx;*.vtt;*.sup;*.ttml"},
            {L"모든 파일", L"*.*"},
        };
        dlg->SetFileTypes(static_cast<UINT>(std::size(filters)), filters);
        dlg->SetFileTypeIndex(1);
    }
    if (FAILED(dlg->Show(app.wnd))) return;
    ComPtr<IShellItemArray> items;
    if (FAILED(dlg->GetResults(&items))) return;
    DWORD n = 0;
    items->GetCount(&n);
    std::vector<fs::path> paths;
    for (DWORD i = 0; i < n; ++i) {
        ComPtr<IShellItem> si;
        PWSTR name = nullptr;
        if (SUCCEEDED(items->GetItemAt(i, &si)) && SUCCEEDED(si->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
            paths.emplace_back(name);
            CoTaskMemFree(name);
        }
    }
    addPaths(paths);
}

// 결과를 알린다. canRetry면 실패했을 때 다시 시도할지 묻고, 그러겠다고 하면 true를 반환한다.
template <class T>
bool report(const std::vector<T>& results, const wchar_t* what, bool canRetry = false) {
    std::wstring detail;
    int ok = 0, failed = 0;
    bool retry = false;
    for (const auto& o : results) {
        if (o.ok) { ++ok; continue; }
        if (++failed > 10) continue;
        if constexpr (std::is_same_v<T, core::Op>) detail += L"\n\n" + o.from.filename().wstring();
        else detail += L"\n\n" + o.path.filename().wstring();
        detail += L"\n  " + o.error;
    }
    if (failed) {
        if (failed > 10) detail += L"\n\n… 외 " + std::to_wstring(failed - 10) + L"개";
        std::wstring msg = std::to_wstring(failed) + L"개 파일을 처리하지 못했습니다." + detail;
        if (canRetry) msg += L"\n\n'취소'를 누르면 이 항목은 건너뛰며, 이전 작업은 계속 되돌릴 수 있습니다.";
        retry = MessageBoxW(app.wnd, msg.c_str(), kTitle, MB_ICONWARNING | (canRetry ? MB_RETRYCANCEL : MB_OK)) == IDRETRY;
    }
    SetWindowTextW(item(IdStatus), (std::to_wstring(ok) + L"개 " + what +
        (failed ? L", " + std::to_wstring(failed) + L"개 실패" : L"")).c_str());
    return retry;
}

// 싱크를 조절한 자막은 저장 대상이 되도록 자동으로 체크한다.
void setShift(int row, int ms) {
    app.subs[row].shiftMs = ms;
    if (ms) app.subs[row].enabled = true;
}

void nudgeSync(int ms) { // 0이면 초기화
    for (int i : syncTargets()) setShift(i, ms ? app.subs[i].shiftMs + ms : 0);
    refresh();
}

// 버튼과 달리 더하지 않고, 입력한 값을 그대로 싱크 값으로 지정한다.
void applySyncInput() {
    const auto targets = syncTargets();
    if (targets.empty()) return;
    wchar_t buf[64] = L"";
    GetWindowTextW(item(IdSyncInput), buf, static_cast<int>(std::size(buf)));
    const auto parsed = core::parseShiftMs(buf);
    if (!parsed) {
        SetWindowTextW(item(IdStatus), L"싱크 입력 형식을 확인하세요. 소수에는 단위가 필요합니다. (예: +1.5s, -500ms, -2초, 250)");
        MessageBeep(MB_ICONWARNING);
        return;
    }
    for (int i : targets) setShift(i, *parsed);
    refresh();
}

void saveSync() {
    std::vector<core::SyncEdit> edits;
    std::vector<size_t> rows;
    for (size_t i = 0; i < app.subs.size(); ++i) {
        if (!app.subs[i].enabled || !app.subs[i].shiftMs) continue;
        core::SyncEdit e;
        e.path = app.subs[i].path;
        e.ms = app.subs[i].shiftMs;
        edits.push_back(e);
        rows.push_back(i);
    }
    if (edits.empty()) return;
    {
        WaitCursor wait;
        core::applySync(edits);
    }
    int clamped = 0;
    for (size_t k = 0; k < edits.size(); ++k) {
        if (!edits[k].ok) continue;
        app.subs[rows[k]].shiftMs = 0;
        clamped += edits[k].clamped > 0;
    }
    if (std::any_of(edits.begin(), edits.end(), [](auto& e) { return e.ok; })) app.history.push_back({{}, edits});
    refresh();
    std::wstring what = L"싱크 저장 완료";
    if (clamped) what += L" (" + std::to_wstring(clamped) + L"개 파일은 0초보다 앞선 자막을 0초로 맞춤)";
    report(edits, what.c_str());
}

// 저장하지 않은 싱크가 있으면 버려도 되는지 묻는다.
// closing이면 창을 닫을 때의 안내로 묻는다.
bool confirmDiscard(bool closing = false) {
    const int n = pendingSync();
    if (!n) return true;
    std::wstring msg = L"저장하지 않은 싱크 조절이 " + std::to_wstring(n) + L"개 있습니다.";
    if (options().copy && unappliedCopySync() > 0)
        msg += L"\n(자막 원본 유지 모드에서는 '변경 예정' 자막을 복사할 때만 적용됩니다. 원본에 직접 저장하려면 '자막 원본 유지'를 해제하세요.)";
    msg += closing ? L"\n저장하지 않고 종료하시겠습니까?" : L"\n저장하지 않고 계속할까요?";
    return MessageBoxW(app.wnd, msg.c_str(), kTitle, MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) == IDYES;
}

// 이동된 파일의 경로를 목록에 반영한다.
void applyMoves(const std::vector<core::Op>& ops) {
    std::vector<std::pair<size_t, fs::path>> changes;
    for (const auto& o : ops) {
        if (!o.ok || o.copy) continue;
        for (size_t i = 0; i < app.subs.size(); ++i)
            if (core::pathKey(app.subs[i].path) == core::pathKey(o.from)) changes.emplace_back(i, o.to);
    }
    for (auto& [i, p] : changes) app.subs[i].path = p;

    changes.clear();
    for (const auto& o : ops) {
        if (!o.ok || o.copy) continue;
        for (size_t i = 0; i < app.videos.size(); ++i)
            if (core::pathKey(app.videos[i]) == core::pathKey(o.from)) changes.emplace_back(i, o.to);
    }
    for (auto& [i, p] : changes) app.videos[i] = p;
    if (!changes.empty()) fillVideoCombo();
}

void run() {
    refresh(); // 그 사이 폴더 내용이 바뀌었을 수 있으므로 다시 확인
    const bool copy = options().copy;
    std::vector<core::Op> ops;
    for (const auto& s : app.subs)
        if (s.status == Status::Ready) ops.push_back({s.path, s.target, copy, false, L"", copy ? s.shiftMs : 0});
    for (size_t i = 0; i < app.videoPlans.size(); ++i)
        if (app.videoPlans[i].status == Status::Ready)
            ops.push_back({app.videos[i], app.videoPlans[i].target, false, false, L"", 0});
    if (ops.empty()) return;
    {
        WaitCursor wait;
        core::execute(ops);
    }
    applyMoves(ops);
    for (const auto& o : ops) {
        if (!o.ok) continue;
        if (o.copy) app.copiedTargets.insert({core::pathKey(o.from), core::pathKey(o.to)});
        if (o.shiftMs)
            for (auto& s : app.subs)
                if (s.path == o.from) s.shiftMs = 0;
    }
    if (std::any_of(ops.begin(), ops.end(), [](auto& o) { return o.ok; })) app.history.push_back({ops, {}});
    refresh();
    report(ops, copy ? L"복사 완료" : L"이름 변경 완료");
}

void undo() {
    if (app.history.empty()) return;
    // 실패한 항목을 기록에 다시 넣으면 그 이전 작업을 되돌릴 수 없게 되므로, 바로 다시 시도하거나 건너뛴다.
    Batch batch = std::move(app.history.back());
    app.history.pop_back();
    if (!batch.edits.empty()) {
        for (bool retry = true; retry;) {
            std::vector<core::SyncEdit> results;
            {
                WaitCursor wait;
                results = core::undoSync(batch.edits);
            }
            batch.edits = core::undoRemaining(batch.edits, results);
            refresh();
            retry = report(results, L"싱크 되돌리기 완료", true);
        }
        return;
    }
    for (bool retry = true; retry;) {
        std::vector<core::Op> results;
        {
            WaitCursor wait;
            results = core::undo(batch.ops);
        }
        for (const auto& x : results)
            if (x.ok && x.copy) app.copiedTargets.erase({core::pathKey(x.to), core::pathKey(x.from)});
        batch.ops = core::undoRemaining(batch.ops, results);
        applyMoves(results);
        refresh();
        retry = report(results, L"되돌리기 완료", true);
    }
}

void assignVideo(int video, bool manual) {
    for (int i : selection(app.list)) {
        app.subs[i].video = video;
        app.subs[i].manual = manual;
        app.subs[i].ambiguous = false;
    }
    if (!manual) core::autoMatch(app.videos, app.subs);
    refresh();
}

void removeSelected(HWND list) {
    const auto sel = selection(list);
    if (sel.empty()) return;
    if (list == app.list) {
        const int unsaved = static_cast<int>(std::count_if(sel.begin(), sel.end(),
                                                           [](int i) { return app.subs[i].shiftMs != 0; }));
        if (unsaved > 0 &&
            MessageBoxW(app.wnd, (L"선택한 자막 중 저장하지 않은 싱크 조절이 " + std::to_wstring(unsaved) +
                        L"개 있습니다. 목록에서 제거할까요?").c_str(),
                        kTitle, MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) != IDYES)
            return;
    }
    for (auto it = sel.rbegin(); it != sel.rend(); ++it) {
        if (list == app.list) {
            const auto key = core::pathKey(app.subs[*it].path);
            for (auto ct = app.copiedTargets.begin(); ct != app.copiedTargets.end();)
                ct = (ct->first == key) ? app.copiedTargets.erase(ct) : std::next(ct);
            app.subs.erase(app.subs.begin() + *it);
            continue;
        }
        app.videos.erase(app.videos.begin() + *it);
        for (auto& s : app.subs) {
            if (s.video == *it) {
                s.video = -1;
                s.manual = false;
            } else if (s.video > *it) {
                --s.video;
            }
        }
    }
    core::autoMatch(app.videos, app.subs);
    rebuild();
}

void openInExplorer(const fs::path& p) {
    if (PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(p.c_str())) {
        SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
    }
}

// 목록에서 오른쪽 클릭(또는 메뉴 키)했을 때. 선택된 행이 있을 때만 메뉴를 띄운다.
void showListMenu(HWND list, POINT pt) {
    const auto sel = selection(list);
    if (sel.empty()) return;
    if (pt.x == -1 && pt.y == -1) { // 키보드로 열면 마우스 위치가 없으므로 선택한 행 옆에 띄운다
        RECT rc{};
        ListView_EnsureVisible(list, sel[0], FALSE);
        ListView_GetItemRect(list, sel[0], &rc, LVIR_LABEL);
        pt = {rc.left, rc.bottom};
        ClientToScreen(list, &pt);
    }
    enum MenuCmd : UINT { CmdRemove = 1, CmdOpen, CmdCheck, CmdUncheck, CmdAssign };
    const HMENU menu = CreatePopupMenu();
    const bool isSub = list == app.list;
    if (isSub) {
        AppendMenuW(menu, MF_STRING, CmdCheck, L"선택 항목 체크");
        AppendMenuW(menu, MF_STRING, CmdUncheck, L"선택 항목 체크 해제");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        if (sel.size() == 1) {
            AppendMenuW(menu, MF_STRING, CmdOpen, L"탐색기에서 열기");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
    } else {
        bool hasTop = false;
        if (sel.size() == 1 && !selection(app.list).empty()) {
            AppendMenuW(menu, MF_STRING, CmdAssign, L"선택한 자막에 이 영상 연결");
            hasTop = true;
        }
        if (sel.size() == 1) {
            AppendMenuW(menu, MF_STRING, CmdOpen, L"탐색기에서 열기");
            hasTop = true;
        }
        if (hasTop) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(menu, MF_STRING, CmdRemove, L"리스트에서 제거");
    const auto chosen = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, app.wnd, nullptr));
    DestroyMenu(menu);
    switch (chosen) {
    case CmdRemove: removeSelected(list); break;
    case CmdOpen: openInExplorer(isSub ? app.subs[sel[0]].path : app.videos[sel[0]]); break;
    case CmdCheck:
        for (int i : sel) app.subs[i].enabled = true;
        refresh();
        break;
    case CmdUncheck:
        for (int i : sel) app.subs[i].enabled = false;
        refresh();
        break;
    case CmdAssign: assignVideo(sel[0], true); break;
    }
}

// 컨트롤 글자의 너비. 옵션을 글자 길이에 맞춰 놓는 데 쓴다.
int textWidth(int id) {
    wchar_t text[128] = L"";
    GetWindowTextW(item(id), text, static_cast<int>(std::size(text)));
    SIZE size{};
    const HDC dc = GetDC(item(id));
    const HGDIOBJ old = SelectObject(dc, app.font);
    GetTextExtentPoint32W(dc, text, lstrlenW(text), &size);
    SelectObject(dc, old);
    ReleaseDC(item(id), dc);
    return size.cx;
}

void layout() {
    RECT rc;
    GetClientRect(app.wnd, &rc);
    const int m = px(10), h = px(28), w = rc.right, gap = px(6);
    // 하나씩 옮기면 옮기는 도중 서로 겹친 화면이 그대로 복사되어 잔상이 남는다.
    // 한꺼번에 옮기고, 이전 화면을 복사하지 않고 새로 그린다.
    HDWP moves = BeginDeferWindowPos(IdLast - IdAddFiles + 1);
    auto place = [&moves](int id, int x, int y, int cx, int cy) {
        constexpr UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS;
        if (moves) moves = DeferWindowPos(moves, item(id), nullptr, x, y, cx, cy, flags);
    };
    int x = m;
    for (int id : {IdAddFiles, IdAddFolder, IdClear}) {
        place(id, x, m, px(100), h);
        x += px(100) + gap;
    }

    // 아래에서부터 상태 줄, 이름 변경 박스(옵션 줄 + 실행 줄), 싱크 매치 박스 순으로 쌓는다.
    const int pad = px(10), title = px(20), boxH = title + h + pad, renameH = boxH + h + gap, boxGap = px(8);
    const int y2 = rc.bottom - m - h, renameY = y2 - boxGap - renameH, syncY = renameY - boxGap - boxH;
    const int optY = renameY + title, y1 = optY + h + gap, y0 = syncY + title, top = m + h + gap;
    // 두 목록 사이의 간격을 끌어 너비를 나눈다. 어느 쪽도 너무 좁아지지 않게 한다.
    const int splitW = px(8), avail = std::max(0, w - 2 * m - splitW), minW = std::min(px(300), avail / 2);
    const int listH = std::max(0, syncY - gap - top);
    const int videoW = std::clamp(avail * app.split[subtitleBased()] / 1000, minW, avail - minW);
    place(IdVideoList, m, top, videoW, listH);
    place(IdList, m + videoW + splitW, top, avail - videoW, listH);
    app.splitRc = {m + videoW, top, m + videoW + splitW, top + listH};

    const int bw = px(120);
    app.syncBox.rc = {m, syncY, w - m, syncY + boxH};
    app.renameBox.rc = {m, renameY, w - m, renameY + renameH};
    // 이름 변경 박스 윗줄: 자막 옵션. 글자 너비에 맞춰 왼쪽부터 차례로 놓는다.
    const int checkW = GetSystemMetricsForDpi(SM_CXMENUCHECK, app.dpi) + px(6), optGap = px(16);
    x = m + pad;
    auto option = [&](int id, int width, int dy, int cy, int after) {
        place(id, x, optY + dy, width, cy);
        x += width + after;
    };
    option(IdBaseLabel, textWidth(IdBaseLabel) + px(6), 0, h, 0);
    option(IdBase, px(190), px(2), px(200), optGap);
    option(IdLang, textWidth(IdLang) + checkW, 0, h, optGap);
    option(IdTagLabel, textWidth(IdTagLabel) + px(6), 0, h, 0);
    option(IdTag, px(80), px(2), px(400), optGap);
    option(IdMove, textWidth(IdMove) + checkW, 0, h, optGap);
    option(IdCopy, textWidth(IdCopy) + checkW, 0, h, 0);
    x = m + pad;
    for (int id = IdSyncM1000; id <= IdSyncP1000; ++id) {
        place(id, x, y0, px(62), h);
        x += px(62) + gap;
    }
    place(IdSyncReset, x, y0, px(56), h);
    x += px(56) + gap;
    place(IdSyncInput, x, y0 + px(1), px(116), h - px(2));
    x += px(116) + gap;
    place(IdSyncApply, x, y0, px(62), h);
    place(IdSyncSave, w - m - pad - bw, y0, bw, h);

    x = w - m - pad;
    for (int id : {IdRun, IdOrder, IdAuto}) {
        x -= bw;
        place(id, x, y1, bw, h);
        x -= gap;
    }
    const int comboX = m + pad + px(130);
    place(IdVideoLabel, m + pad, y1, px(130), h);
    place(IdVideo, comboX, y1 + px(2), std::max(0, x - comboX), px(400));

    place(IdUndo, w - m - pad - bw, y2, bw, h);
    place(IdStatus, m, y2, std::max(0, w - 2 * m - pad - bw - gap), h);
    // 열 너비를 바꿀 때마다 목록을 다시 그리지 않고 마지막에 한 번만 그린다.
    for (HWND list : {app.videoList, app.list}) SetWindowRedraw(list, FALSE);
    if (moves) EndDeferWindowPos(moves);

    if (app.resetColumns) {
        app.resetColumns = false;
        app.fittingColumns = true;
        RECT lc;
        GetClientRect(app.videoList, &lc);
        const int countW = px(60), syncW = px(122), status = px(160);
        if (subtitleBased()) {
            const int name = std::max(px(80), (static_cast<int>(lc.right) - px(160)) / 2);
            ListView_SetColumnWidth(app.videoList, 0, name);
            ListView_SetColumnWidth(app.videoList, 1, name);
            ListView_SetColumnWidth(app.videoList, 2, px(160));
        } else {
            ListView_SetColumnWidth(app.videoList, 0, std::max(px(80), static_cast<int>(lc.right) - countW));
            ListView_SetColumnWidth(app.videoList, 1, countW);
        }
        GetClientRect(app.list, &lc);
        const int each = std::max(px(80), (static_cast<int>(lc.right) - status - syncW) / 2);
        ListView_SetColumnWidth(app.list, 0, each);
        ListView_SetColumnWidth(app.list, 1, each);
        ListView_SetColumnWidth(app.list, 2, syncW);
        ListView_SetColumnWidth(app.list, 3, status);
        app.fittingColumns = false;
        for (HWND list : {app.videoList, app.list}) app.columnWant[list] = columnWidths(list);
    }
    // 창이나 목록 너비가 바뀌면 이름 열이 차이를 나눠 갖고, 사용자가 정한 다른 열 너비는 유지한다.
    for (HWND list : {app.videoList, app.list}) fitList(list);
    for (HWND list : {app.videoList, app.list}) SetWindowRedraw(list, TRUE);
    // 창을 끄는 동안에는 WM_PAINT가 밀리므로 바로 그린다.
    RedrawWindow(app.wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void addColumns(HWND list, std::initializer_list<const wchar_t*> names) {
    int i = 0;
    for (const wchar_t* name : names) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_SUBITEM;
        c.pszText = const_cast<wchar_t*>(name);
        c.iSubItem = i;
        ListView_InsertColumn(list, i++, &c);
    }
}

// 이름 기준에 따라 새 이름이 표시되는 목록이 달라진다.
void applyBaseColumns() {
    app.resetColumns = true;
    while (ListView_DeleteColumn(app.videoList, 0)) {}
    if (subtitleBased()) addColumns(app.videoList, {L"현재 영상", L"새 영상 이름", L"상태"});
    else addColumns(app.videoList, {L"영상", L"자막"});
    LVCOLUMNW c{};
    c.mask = LVCF_TEXT;
    c.pszText = const_cast<wchar_t*>(subtitleBased() ? L"영상" : L"새 자막 이름");
    ListView_SetColumn(app.list, 1, &c);
}

void updateFont() {
    NONCLIENTMETRICSW ncm{sizeof(ncm)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, app.dpi);
    const HFONT old = app.font;
    app.font = CreateFontIndirectW(&ncm.lfMessageFont);
    for (int id = IdAddFiles; id <= IdLast; ++id) SetWindowFont(item(id), app.font, TRUE);
    if (old) DeleteObject(old);
}

void create(HWND wnd) {
    app.wnd = wnd;
    app.dpi = GetDpiForWindow(wnd);
    auto makeEx = [&](DWORD exStyle, const wchar_t* cls, const wchar_t* text, DWORD style, int id) {
        return CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, wnd,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    };
    auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id) {
        return makeEx(0, cls, text, style, id);
    };
    const DWORD button = WS_TABSTOP | BS_PUSHBUTTON, check = WS_TABSTOP | BS_AUTOCHECKBOX;
    const DWORD label = SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX;
    make(L"BUTTON", L"파일 추가", button, IdAddFiles);
    make(L"BUTTON", L"폴더 추가", button, IdAddFolder);
    make(L"BUTTON", L"목록 비우기", button, IdClear);
    const DWORD listStyle = WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_SHOWSELALWAYS;
    app.videoList = make(WC_LISTVIEWW, L"", listStyle, IdVideoList);
    app.list = make(WC_LISTVIEWW, L"", listStyle, IdList);
    make(L"BUTTON", L"-1초", button, IdSyncM1000);
    make(L"BUTTON", L"-100ms", button, IdSyncM100);
    make(L"BUTTON", L"-50ms", button, IdSyncM50);
    make(L"BUTTON", L"+50ms", button, IdSyncP50);
    make(L"BUTTON", L"+100ms", button, IdSyncP100);
    make(L"BUTTON", L"+1초", button, IdSyncP1000);
    make(L"BUTTON", L"초기화", button, IdSyncReset);
    makeEx(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, IdSyncInput);
    Edit_SetCueBannerTextFocused(item(IdSyncInput), L"예: +1.5s, -500ms", TRUE);
    make(L"BUTTON", L"값 지정", button, IdSyncApply);
    make(L"BUTTON", L"싱크 저장", button, IdSyncSave);
    make(L"STATIC", L"이름 기준:", label, IdBaseLabel);
    make(L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, IdBase);
    ComboBox_AddString(item(IdBase), L"영상 (자막 이름을 변경)");
    ComboBox_AddString(item(IdBase), L"자막 (영상 이름을 변경)");
    make(L"BUTTON", L"언어 태그 유지 (.ko 등)", check, IdLang);
    make(L"STATIC", L"언어 태그 추가:", label, IdTagLabel);
    make(L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, IdTag);
    ComboBox_AddString(item(IdTag), L"안 함");
    for (const wchar_t* tag : kTags) ComboBox_AddString(item(IdTag), tag);
    make(L"BUTTON", L"자막을 영상 폴더에 저장", check, IdMove);
    make(L"BUTTON", L"자막 원본 유지", check, IdCopy);
    loadOptions();
    make(L"STATIC", L"선택한 자막의 영상:", label, IdVideoLabel);
    make(L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, IdVideo);
    make(L"BUTTON", L"자동으로 되돌림", button, IdAuto);
    make(L"BUTTON", L"나머지 순서대로", button, IdOrder);
    make(L"BUTTON", L"이름 바꾸기", button, IdRun);
    make(L"STATIC", L"", label, IdStatus);
    make(L"BUTTON", L"실행 취소", button, IdUndo);

    ListView_SetExtendedListViewStyle(app.list,
        LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    ListView_SetExtendedListViewStyle(app.videoList,
        LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    addColumns(app.list, {L"현재 자막", L"", L"싱크", L"상태"});
    applyBaseColumns();
    const HWND header = ListView_GetHeader(app.list);
    SetWindowLongPtrW(header, GWL_STYLE, GetWindowLongPtrW(header, GWL_STYLE) | HDS_CHECKBOXES);
    DragAcceptFiles(wnd, TRUE);
    updateFont();
    rebuild();
}

void command(int id, int code) {
    if (id == IdVideo) {
        if (code == CBN_SELCHANGE) assignVideo(ComboBox_GetCurSel(item(IdVideo)) - 1, true);
        return;
    }
    if (id == IdTag) {
        if (code == CBN_SELCHANGE) refresh();
        return;
    }
    if (id == IdBase) {
        if (code == CBN_SELCHANGE) {
            applyBaseColumns();
            layout();
            refresh();
        }
        return;
    }
    if (code != BN_CLICKED) return;
    switch (id) {
    case IdAddFiles: browse(false); break;
    case IdAddFolder: browse(true); break;
    case IdClear:
        if (!confirmDiscard()) break;
        app.videos.clear();
        app.subs.clear();
        rebuild();
        break;
    case IdLang: case IdMove: case IdCopy: refresh(); break;
    case IdAuto: assignVideo(-1, false); break;
    case IdOrder: core::matchInOrder(app.videos, app.subs); refresh(); break;
    case IdRun: run(); break;
    case IdUndo: undo(); break;
    case IdSyncM1000: nudgeSync(-1000); break;
    case IdSyncM100: nudgeSync(-100); break;
    case IdSyncM50: nudgeSync(-50); break;
    case IdSyncP50: nudgeSync(50); break;
    case IdSyncP100: nudgeSync(100); break;
    case IdSyncP1000: nudgeSync(1000); break;
    case IdSyncReset: nudgeSync(0); break;
    case IdSyncApply: applySyncInput(); break;
    case IdSyncSave: saveSync(); break;
    }
}

LRESULT notify(LPARAM lp) {
    const auto* hdr = reinterpret_cast<NMHDR*>(lp);
    if (hdr->code == HDN_ITEMSTATEICONCLICK && hdr->hwndFrom == ListView_GetHeader(app.list)) {
        const bool on = !allEnabled();
        for (auto& s : app.subs) s.enabled = on;
        refresh();
        return TRUE; // 체크 표시는 refresh()가 직접 갱신한다
    }
    const HWND owner = GetParent(hdr->hwndFrom);
    if ((owner == app.list || owner == app.videoList) && hdr->hwndFrom == ListView_GetHeader(owner) && !app.fittingColumns) {
        // 머리글은 그리기 알림 등 다른 구조체의 알림도 보내므로, 종류를 먼저 확인한 뒤에 NMHEADER로 읽는다.
        const bool changing = hdr->code == HDN_ITEMCHANGINGW || hdr->code == HDN_ITEMCHANGINGA;
        const bool changed = hdr->code == HDN_ITEMCHANGEDW || hdr->code == HDN_ITEMCHANGEDA;
        if (!changing && !changed) return 0;
        auto* h = reinterpret_cast<NMHEADERW*>(lp);
        const bool width = h->pitem && (h->pitem->mask & HDI_WIDTH);
        if (width && changing) {
            // 마지막 열은 늘 남은 너비를 채운다. 다른 열은 머리글을 가리지 않는 만큼만 줄어들고,
            // 마지막 열을 밀어내 가로 스크롤이 생기지 않는 만큼만 늘어난다.
            const int n = columnCount(owner), minW = columnMin(owner, h->iItem);
            if (h->iItem == n - 1) {
                h->pitem->cxy = std::max(minW, fillWidth(owner));
            } else {
                const int maxW = fillWidth(owner) + ListView_GetColumnWidth(owner, h->iItem) - columnMin(owner, n - 1);
                h->pitem->cxy = std::max(minW, std::min(h->pitem->cxy, maxW));
            }
            return FALSE;
        }
        if (width && changed) {
            app.columnWant[owner] = columnWidths(owner); // 사용자가 정한 너비를 먼저 기억하고
            fitColumns(owner);                           // 마지막 열이 남은 너비를 채운다
            app.columnWant[owner] = columnWidths(owner);
        }
        return 0;
    }
    if (hdr->hwndFrom != app.list && hdr->hwndFrom != app.videoList) return 0;
    const bool isVideo = hdr->hwndFrom == app.videoList;
    if (hdr->code == LVN_ITEMCHANGED && !isVideo && !app.updating) {
        const auto* n = reinterpret_cast<NMLISTVIEW*>(lp);
        if (!(n->uChanged & LVIF_STATE) || n->iItem < 0) return 0;
        if ((n->uNewState ^ n->uOldState) & LVIS_STATEIMAGEMASK) {
            app.subs[n->iItem].enabled = ListView_GetCheckState(app.list, n->iItem) != 0;
            scheduleRefresh();
        } else if ((n->uNewState ^ n->uOldState) & LVIS_SELECTED) {
            scheduleSyncSelection();
        }
    } else if (hdr->code == NM_DBLCLK && isVideo) {
        const auto* act = reinterpret_cast<NMITEMACTIVATE*>(lp);
        if (act->iItem >= 0 && !selection(app.list).empty()) assignVideo(act->iItem, true);
    } else if (hdr->code == LVN_KEYDOWN) {
        const WORD key = reinterpret_cast<NMLVKEYDOWN*>(lp)->wVKey;
        if (key == VK_DELETE) removeSelected(hdr->hwndFrom);
        if (key == 'A' && GetKeyState(VK_CONTROL) < 0) {
            app.updating = true;
            ListView_SetItemState(hdr->hwndFrom, -1, LVIS_SELECTED, LVIS_SELECTED);
            app.updating = false;
            if (!isVideo) syncSelection();
        }
    } else if (hdr->code == NM_CUSTOMDRAW) {
        auto* cd = reinterpret_cast<NMLVCUSTOMDRAW*>(lp);
        if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (cd->nmcd.dwDrawStage != CDDS_ITEMPREPAINT) return 0;
        if (isVideo) {
            const bool hi = app.highlightedVideos.count(static_cast<int>(cd->nmcd.dwItemSpec)) > 0;
            const bool hasPlan = cd->nmcd.dwItemSpec < app.videoPlans.size();
            const Status st = hasPlan ? app.videoPlans[cd->nmcd.dwItemSpec].status : Status::Ready;
            if (hasPlan) {
                if (st == Status::NoMatch || st == Status::Same) cd->clrText = GetSysColor(COLOR_GRAYTEXT);
                else if (isProblem(st)) cd->clrText = RGB(190, 40, 30);
            }
            // 선택한 자막과 짝지어진 영상을 강조한다. (고대비/자막 기준에서도 글자 대비 유지)
            if (hi) {
                cd->clrTextBk = RGB(255, 236, 170);
                if (!hasPlan) cd->clrText = RGB(0, 0, 0);
                else if (isProblem(st)) cd->clrText = RGB(170, 20, 15);
                else if (st == Status::NoMatch || st == Status::Same) cd->clrText = RGB(90, 90, 90);
                else cd->clrText = RGB(0, 0, 0);
            }
        } else if (cd->nmcd.dwItemSpec < app.subs.size()) {
            const auto& sub = app.subs[cd->nmcd.dwItemSpec];
            const bool copied = isJustCopied(sub, subtitleBased(), options().copy);
            if (copied) cd->clrText = GetSysColor(COLOR_GRAYTEXT);
            else if (isProblem(sub.status)) cd->clrText = RGB(190, 40, 30);
            else if (sub.status != Status::Ready && sub.status != Status::Source) cd->clrText = GetSysColor(COLOR_GRAYTEXT);
        }
    }
    return 0;
}

LRESULT CALLBACK wndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: create(wnd); return 0;
    case WM_SIZE: layout(); return 0;
    case WM_SETCURSOR: {
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(wnd, &pt);
        if (reinterpret_cast<HWND>(wp) == wnd && LOWORD(lp) == HTCLIENT && (app.dragOffset >= 0 || PtInRect(&app.splitRc, pt))) {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            return TRUE;
        }
        break;
    }
    case WM_LBUTTONDOWN: {
        const POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (PtInRect(&app.splitRc, pt)) {
            app.dragOffset = pt.x - app.splitRc.left;
            SetCapture(wnd);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (app.dragOffset >= 0) {
            RECT rc;
            GetClientRect(wnd, &rc);
            const int m = px(10), avail = std::max(1, static_cast<int>(rc.right) - 2 * m - px(8));
            const int videoW = GET_X_LPARAM(lp) - app.dragOffset - m;
            app.split[subtitleBased()] = std::clamp(MulDiv(videoW, 1000, avail), 100, 900);
            layout();
        }
        return 0;
    case WM_LBUTTONUP:
        if (app.dragOffset >= 0) ReleaseCapture();
        return 0;
    case WM_CAPTURECHANGED:
        app.dragOffset = -1;
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        const HDC dc = BeginPaint(wnd, &ps);
        drawBox(dc, app.syncBox);
        drawBox(dc, app.renameBox);
        EndPaint(wnd, &ps);
        return 0;
    }
    case WM_COMMAND: command(LOWORD(wp), HIWORD(wp)); return 0;
    case WM_NOTIFY: return notify(lp);
    case WM_APP_REFRESH:
        app.refreshPending = false;
        app.selPending = false;
        refresh();
        return 0;
    case WM_APP_SYNCSEL:
        app.selPending = false;
        if (!app.refreshPending) syncSelection();
        return 0;
    case WM_CONTEXTMENU: {
        const auto from = reinterpret_cast<HWND>(wp);
        if (from != app.list && from != app.videoList) break;
        showListMenu(from, {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
        return 0;
    }
    case WM_GETMINMAXINFO: {
        const UINT dpi = GetDpiForWindow(wnd);
        reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = {MulDiv(1000, dpi, 96), MulDiv(510, dpi, 96)};
        return 0;
    }
    case WM_DPICHANGED: {
        const UINT old = app.dpi;
        app.dpi = HIWORD(wp);
        // 기억해 둔 열 너비는 픽셀 값이므로 새 배율에 맞춰 늘리거나 줄인다.
        for (auto& [list, want] : app.columnWant)
            for (int& width : want) width = MulDiv(width, static_cast<int>(app.dpi), static_cast<int>(old));
        updateFont();
        const auto* r = reinterpret_cast<RECT*>(lp);
        SetWindowPos(wnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        return 0;
    }
    case WM_DROPFILES: {
        const auto drop = reinterpret_cast<HDROP>(wp);
        std::vector<fs::path> paths;
        const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; ++i) {
            std::wstring s(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
            s.resize(DragQueryFileW(drop, i, s.data(), static_cast<UINT>(s.size())));
            paths.emplace_back(s);
        }
        DragFinish(drop);
        addPaths(paths);
        return 0;
    }
    case WM_CLOSE:
        if (confirmDiscard(true)) DestroyWindow(wnd);
        return 0;
    case WM_ENDSESSION: // Windows 종료 시에는 WM_DESTROY가 오지 않는다
        if (wp) saveSettings();
        return 0;
    case WM_DESTROY:
        saveSettings();
        if (app.font) {
            DeleteObject(app.font);
            app.font = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 1;
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    auto loadIcon = [inst](int cx, int cy) { // app.rc의 1번 아이콘
        return static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                             GetSystemMetrics(cx), GetSystemMetrics(cy), 0));
    };
    wc.hIcon = loadIcon(SM_CXICON, SM_CYICON);
    wc.hIconSm = loadIcon(SM_CXSMICON, SM_CYSMICON);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = L"SubtitleRenamerWindow";
    RegisterClassExW(&wc);

    const UINT dpi = GetDpiForSystem();
    const HWND wnd = CreateWindowExW(0, wc.lpszClassName, kTitle, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                     CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(1100, dpi, 96), MulDiv(600, dpi, 96),
                                     nullptr, nullptr, inst, nullptr);
    if (!wnd) return 1;
    if (!showAtSavedPlace()) ShowWindow(wnd, show);

    // exe 아이콘 위에 파일을 끌어다 놓은 경우
    int argc = 0;
    if (PWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        std::vector<fs::path> paths(argv + 1, argv + argc);
        LocalFree(argv);
        if (!paths.empty()) addPaths(paths);
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        const HWND syncEdit = item(IdSyncInput);
        if ((msg.message == WM_KEYDOWN || msg.message == WM_CHAR) && msg.wParam == VK_RETURN && GetFocus() == syncEdit) {
            if (msg.message == WM_KEYDOWN) applySyncInput();
            continue;
        }
        if (msg.message == WM_KEYDOWN) {
            const bool ctrl = GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0;
            const bool shift = GetKeyState(VK_SHIFT) < 0;
            if (msg.wParam == VK_F5) {
                refresh();
                continue;
            }
            if (ctrl && !shift && msg.wParam == 'Z' && GetFocus() != syncEdit) {
                if (!app.history.empty() && !(msg.lParam & (1 << 30))) undo(); // 누르고 있어도 한 번만
                continue;
            }
            if (ctrl && msg.wParam == 'O') {
                browse(shift);
                continue;
            }
            if (ctrl && !shift && msg.wParam == 'A' && GetFocus() == syncEdit) {
                Edit_SetSel(syncEdit, 0, -1);
                continue;
            }
        }
        if (IsDialogMessageW(wnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}
