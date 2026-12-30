// Win32 GUI
#include "core.h"
#include "sync.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <set>

using Microsoft::WRL::ComPtr;
using core::Status;
namespace fs = std::filesystem;

namespace {

enum Id : int {
    IdAddFiles = 100, IdAddFolder, IdClear, IdList, IdVideoLabel, IdVideo, IdAuto, IdOrder,
    IdLang, IdMove, IdCopy, IdStatus, IdUndo, IdRun, IdVideoList,
    IdSyncLabel, IdSyncM1000, IdSyncM100, IdSyncM50, IdSyncP50, IdSyncP100, IdSyncP1000, IdSyncReset, IdSyncSave,
    IdBaseLabel, IdBase,
    IdTagLabel, IdTag,
    IdLast = IdTag
};

// core::languageSuffix가 알아보는 태그여야 다시 불러왔을 때 중복해서 붙지 않는다.
constexpr const wchar_t* kTags[] = {L".ko", L".kor", L".en", L".eng", L".ja", L".jpn",
                                    L".zh", L".chs", L".cht", L".es", L".fr", L".de"};

constexpr wchar_t kTitle[] = L"Subtitle Renamer";

// 실행 취소 단위. 이름 변경/복사 또는 싱크 저장 중 하나만 담긴다.
struct Batch {
    std::vector<core::Op> ops;
    std::vector<core::SyncEdit> edits;
};

struct App {
    HWND wnd = nullptr;
    HWND videoList = nullptr, list = nullptr; // 왼쪽 영상, 오른쪽 자막
    HFONT font = nullptr;
    UINT dpi = 96;
    bool updating = false; // 코드로 목록을 바꾸는 동안의 알림은 무시
    std::vector<fs::path> videos;
    std::vector<core::VideoPlan> videoPlans; // 자막 기준일 때만 채워진다
    std::vector<core::Subtitle> subs;
    std::vector<Batch> history;
} app;

int px(int v) { return MulDiv(v, static_cast<int>(app.dpi), 96); }
HWND item(int id) { return GetDlgItem(app.wnd, id); }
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

std::vector<int> selection(HWND list) {
    std::vector<int> r;
    for (int i = -1; (i = ListView_GetNextItem(list, i, LVNI_SELECTED)) >= 0;) r.push_back(i);
    return r;
}

void setCell(HWND list, int row, int col, const std::wstring& text) {
    ListView_SetItemText(list, row, col, const_cast<wchar_t*>(text.c_str()));
}

std::wstring syncText(const core::Subtitle& s) {
    if (!core::canShift(s.path)) return L"미지원";
    if (!s.shiftMs) return L"0";
    wchar_t buf[32];
    swprintf_s(buf, L"%+.2f초", s.shiftMs / 1000.0);
    return buf;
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
    EnableWindow(item(IdVideo), on);
    EnableWindow(item(IdAuto), on);
    int v = sel.empty() ? -2 : app.subs[sel[0]].video;
    for (int i : sel) if (app.subs[i].video != v) v = -2;
    ComboBox_SetCurSel(item(IdVideo), v == -2 ? -1 : v + 1); // 0번은 "(지정 안 함)"
    const auto targets = syncTargets();
    SetWindowTextW(item(IdSyncLabel), (L"싱크 매치 (" + std::to_wstring(targets.size()) + L"개 선택됨)").c_str());
    for (int id = IdSyncM1000; id <= IdSyncReset; ++id) EnableWindow(item(id), !targets.empty());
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
        ready += s.status == Status::Ready;
        // 이름이 서로 다른 자막은 영상 쪽에서 한 번만 센다.
        problem += s.enabled && isProblem(s.status) && s.status != Status::Mismatch;
        if (s.video >= 0) ++count[s.video];
        setCell(app.list, i, 0, s.path.filename().wstring());
        setCell(app.list, i, 1, !bySub ? s.target.filename().wstring()
                              : s.video < 0 ? L"" : app.videos[s.video].filename().wstring());
        setCell(app.list, i, 2, syncText(s));
        setCell(app.list, i, 3, statusText(s.status));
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
    }
    SetWindowTextW(item(IdStatus), text.c_str());
    SetWindowTextW(item(IdRun), opt.copy ? L"새 이름으로 복사" : bySub ? L"영상 이름 변경" : L"자막 이름 변경");
    for (int id : {IdLang, IdMove, IdCopy, IdTagLabel, IdTag}) EnableWindow(item(id), !bySub);
    // 원본 유지 모드에서는 원본을 고치지 않고 복사본에만 싱크를 적용한다.
    SetWindowTextW(item(IdSyncSave), opt.copy ? L"복사본에 적용됨" : L"싱크 저장");
    EnableWindow(item(IdSyncSave), !opt.copy && pendingSync() > 0);
    EnableWindow(item(IdRun), ready > 0);
    EnableWindow(item(IdUndo), !app.history.empty());
    EnableWindow(item(IdOrder), !app.videos.empty() && !app.subs.empty());
    syncHeaderCheck();
    syncSelection();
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
        SendMessageW(list, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(list, nullptr, TRUE);
    }
}

void addPaths(const std::vector<fs::path>& paths) {
    const HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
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
        if (!fs::is_directory(p, ec)) {
            if (fs::is_regular_file(p, ec)) add(p);
            continue;
        }
        fs::recursive_directory_iterator it(p, fs::directory_options::skip_permission_denied, ec), end;
        while (!ec && it != end) {
            std::error_code fileError;
            if (it->is_regular_file(fileError)) add(it->path());
            it.increment(ec);
        }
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
    SetCursor(old);
}

void browse(bool folder) {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
    FILEOPENDIALOGOPTIONS o{};
    dlg->GetOptions(&o);
    dlg->SetOptions(o | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : 0));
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

template <class T>
void report(const std::vector<T>& results, const wchar_t* what) {
    std::wstring detail;
    int ok = 0, failed = 0;
    for (const auto& o : results) {
        if (o.ok) { ++ok; continue; }
        if (++failed > 10) continue;
        if constexpr (std::is_same_v<T, core::Op>) detail += L"\n\n" + o.from.filename().wstring();
        else detail += L"\n\n" + o.path.filename().wstring();
        detail += L"\n  " + o.error;
    }
    if (failed) {
        if (failed > 10) detail += L"\n\n… 외 " + std::to_wstring(failed - 10) + L"개";
        MessageBoxW(app.wnd, (std::to_wstring(failed) + L"개 파일을 처리하지 못했습니다." + detail).c_str(),
                    kTitle, MB_ICONWARNING);
    }
    SetWindowTextW(item(IdStatus), (std::to_wstring(ok) + L"개 " + what +
        (failed ? L", " + std::to_wstring(failed) + L"개 실패" : L"")).c_str());
}

void nudgeSync(int ms) { // 0이면 초기화
    for (int i : syncTargets()) app.subs[i].shiftMs = ms ? app.subs[i].shiftMs + ms : 0;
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
    core::applySync(edits);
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
bool confirmDiscard() {
    const int n = pendingSync();
    return !n || MessageBoxW(app.wnd, (L"저장하지 않은 싱크 조절이 " + std::to_wstring(n) +
                             L"개 있습니다. 저장하지 않고 계속할까요?").c_str(),
                             kTitle, MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) == IDYES;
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
    core::execute(ops);
    applyMoves(ops);
    for (const auto& o : ops)
        if (o.ok && o.shiftMs)
            for (auto& s : app.subs)
                if (s.path == o.from) s.shiftMs = 0;
    if (std::any_of(ops.begin(), ops.end(), [](auto& o) { return o.ok; })) app.history.push_back({ops, {}});
    refresh();
    report(ops, copy ? L"복사 완료" : L"이름 변경 완료");
}

void undo() {
    if (app.history.empty()) return;
    const Batch batch = std::move(app.history.back());
    app.history.pop_back();
    if (!batch.edits.empty()) {
        const auto edits = core::undoSync(batch.edits);
        refresh();
        report(edits, L"싱크 되돌리기 완료");
        return;
    }
    const auto ops = core::undo(batch.ops);
    applyMoves(ops);
    refresh();
    report(ops, L"되돌리기 완료");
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
    for (auto it = sel.rbegin(); it != sel.rend(); ++it) {
        if (list == app.list) {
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
    constexpr UINT remove = 1;
    const HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, remove, L"리스트에서 제거");
    const auto chosen = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, app.wnd, nullptr));
    DestroyMenu(menu);
    if (chosen == remove) removeSelected(list);
}

void layout() {
    RECT rc;
    GetClientRect(app.wnd, &rc);
    const int m = px(10), h = px(28), w = rc.right, gap = px(6);
    auto place = [](int id, int x, int y, int cx, int cy) {
        SetWindowPos(item(id), nullptr, x, y, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE);
    };
    int x = m;
    for (int id : {IdAddFiles, IdAddFolder, IdClear}) {
        place(id, x, m, px(100), h);
        x += px(100) + gap;
    }
    x += px(10);
    place(IdBaseLabel, x, m, px(70), h);
    place(IdBase, x + px(70), m + px(2), px(190), px(200));
    x += px(70 + 190 + 16);
    place(IdLang, x, m, px(165), h);
    x += px(165);
    place(IdTagLabel, x, m, px(100), h);
    place(IdTag, x + px(100), m + px(2), px(80), px(400));
    place(IdMove, m, m + h + gap, px(190), h);
    place(IdCopy, m + px(190), m + h + gap, px(130), h);

    const int y2 = rc.bottom - m - h, y1 = y2 - gap - h, y0 = y1 - gap - h, top = m + 2 * (h + gap);
    const int listH = std::max(0, y0 - gap - top), videoW = (w - 2 * m - gap) * (subtitleBased() ? 5 : 4) / 10;
    place(IdVideoList, m, top, videoW, listH);
    place(IdList, m + videoW + gap, top, w - 2 * m - gap - videoW, listH);

    const int bw = px(120);
    place(IdSyncLabel, m, y0, px(170), h);
    x = m + px(170);
    for (int id = IdSyncM1000; id <= IdSyncReset; ++id) {
        place(id, x, y0, px(74), h);
        x += px(74) + gap;
    }
    place(IdSyncSave, w - m - bw, y0, bw, h);
    place(IdOrder, w - m - bw, y1, bw, h);
    place(IdAuto, w - m - 2 * bw - gap, y1, bw, h);
    place(IdVideoLabel, m, y1, px(130), h);
    place(IdVideo, m + px(130), y1 + px(2), std::max(0, w - 2 * m - px(130) - 2 * bw - 2 * gap), px(400));

    place(IdRun, w - m - bw, y2, bw, h);
    place(IdUndo, w - m - 2 * bw - gap, y2, bw, h);
    place(IdStatus, m, y2, std::max(0, w - 2 * m - 2 * bw - 2 * gap), h);

    RECT lc;
    GetClientRect(app.videoList, &lc);
    const int countW = px(60), syncW = px(64), status = px(160);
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
    auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id) {
        return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, wnd,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    };
    const DWORD button = WS_TABSTOP | BS_PUSHBUTTON, check = WS_TABSTOP | BS_AUTOCHECKBOX;
    const DWORD label = SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX;
    make(L"BUTTON", L"파일 추가", button, IdAddFiles);
    make(L"BUTTON", L"폴더 추가", button, IdAddFolder);
    make(L"BUTTON", L"목록 비우기", button, IdClear);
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
    const DWORD listStyle = WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_SHOWSELALWAYS;
    app.videoList = make(WC_LISTVIEWW, L"", listStyle, IdVideoList);
    app.list = make(WC_LISTVIEWW, L"", listStyle, IdList);
    make(L"STATIC", L"", label, IdSyncLabel);
    make(L"BUTTON", L"-1초", button, IdSyncM1000);
    make(L"BUTTON", L"-100ms", button, IdSyncM100);
    make(L"BUTTON", L"-50ms", button, IdSyncM50);
    make(L"BUTTON", L"+50ms", button, IdSyncP50);
    make(L"BUTTON", L"+100ms", button, IdSyncP100);
    make(L"BUTTON", L"+1초", button, IdSyncP1000);
    make(L"BUTTON", L"초기화", button, IdSyncReset);
    make(L"BUTTON", L"싱크 저장", button, IdSyncSave);
    make(L"STATIC", L"선택한 자막의 영상:", label, IdVideoLabel);
    make(L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, IdVideo);
    make(L"BUTTON", L"자동으로 되돌림", button, IdAuto);
    make(L"BUTTON", L"나머지 순서대로", button, IdOrder);
    make(L"STATIC", L"", label, IdStatus);
    make(L"BUTTON", L"실행 취소", button, IdUndo);
    make(L"BUTTON", L"이름 바꾸기", button, IdRun);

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
    if (hdr->hwndFrom != app.list && hdr->hwndFrom != app.videoList) return 0;
    const bool isVideo = hdr->hwndFrom == app.videoList;
    if (hdr->code == LVN_ITEMCHANGED && !isVideo && !app.updating) {
        const auto* n = reinterpret_cast<NMLISTVIEW*>(lp);
        if (!(n->uChanged & LVIF_STATE) || n->iItem < 0) return 0;
        if ((n->uNewState ^ n->uOldState) & LVIS_STATEIMAGEMASK) {
            app.subs[n->iItem].enabled = ListView_GetCheckState(app.list, n->iItem) != 0;
            refresh();
        } else if ((n->uNewState ^ n->uOldState) & LVIS_SELECTED) {
            syncSelection();
        }
    } else if (hdr->code == LVN_KEYDOWN) {
        const WORD key = reinterpret_cast<NMLVKEYDOWN*>(lp)->wVKey;
        if (key == VK_DELETE) removeSelected(hdr->hwndFrom);
        if (key == 'A' && GetKeyState(VK_CONTROL) < 0) ListView_SetItemState(hdr->hwndFrom, -1, LVIS_SELECTED, LVIS_SELECTED);
    } else if (hdr->code == NM_CUSTOMDRAW) {
        auto* cd = reinterpret_cast<NMLVCUSTOMDRAW*>(lp);
        if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (cd->nmcd.dwDrawStage != CDDS_ITEMPREPAINT) return 0;
        if (isVideo) {
            if (cd->nmcd.dwItemSpec < app.videoPlans.size()) {
                const auto s = app.videoPlans[cd->nmcd.dwItemSpec].status;
                if (s == Status::NoMatch || s == Status::Same) cd->clrText = GetSysColor(COLOR_GRAYTEXT);
                else if (isProblem(s)) cd->clrText = RGB(190, 40, 30);
            }
            // 선택한 자막과 짝지어진 영상을 강조한다.
            for (int i : selection(app.list))
                if (app.subs[i].video == static_cast<int>(cd->nmcd.dwItemSpec)) {
                    cd->clrTextBk = RGB(255, 236, 170);
                    if (app.videoPlans.empty()) cd->clrText = RGB(0, 0, 0);
                }
        } else if (cd->nmcd.dwItemSpec < app.subs.size()) {
            const auto s = app.subs[cd->nmcd.dwItemSpec].status;
            if (isProblem(s)) cd->clrText = RGB(190, 40, 30);
            else if (s != Status::Ready && s != Status::Source) cd->clrText = GetSysColor(COLOR_GRAYTEXT);
        }
    }
    return 0;
}

LRESULT CALLBACK wndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: create(wnd); return 0;
    case WM_SIZE: layout(); return 0;
    case WM_COMMAND: command(LOWORD(wp), HIWORD(wp)); return 0;
    case WM_NOTIFY: return notify(lp);
    case WM_CONTEXTMENU: {
        const auto from = reinterpret_cast<HWND>(wp);
        if (from != app.list && from != app.videoList) break;
        showListMenu(from, {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
        return 0;
    }
    case WM_GETMINMAXINFO: {
        const UINT dpi = GetDpiForWindow(wnd);
        reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = {MulDiv(1000, dpi, 96), MulDiv(440, dpi, 96)};
        return 0;
    }
    case WM_DPICHANGED: {
        app.dpi = HIWORD(wp);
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
        if (confirmDiscard()) DestroyWindow(wnd);
        return 0;
    case WM_ENDSESSION: // Windows 종료 시에는 WM_DESTROY가 오지 않는다
        if (wp) saveSettings();
        return 0;
    case WM_DESTROY:
        saveSettings();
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
        if (IsDialogMessageW(wnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}
