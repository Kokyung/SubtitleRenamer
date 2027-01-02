#include "core.h"
#include "sync.h"

#include <windows.h>

#include <cstdio>
#include <fstream>

using namespace core;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { ++failures; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static std::optional<Episode> one(const wchar_t* n) { return parseEpisodes({n})[0]; }
static void ep(int line, const wchar_t* n, int season, int num, Kind k = Kind::Episode) {
    const auto e = one(n);
    if (!e || e->season.value_or(-1) != season || e->number != num || e->kind != k) {
        ++failures;
        std::printf("FAIL line %d: season=%d number=%d\n", line, e ? e->season.value_or(-1) : -9, e ? e->number : -9);
    }
}
#define EP(...) ep(__LINE__, __VA_ARGS__)

static std::vector<Subtitle> match(const std::vector<fs::path>& v, const std::vector<fs::path>& s) {
    std::vector<Subtitle> r(s.size());
    for (size_t i = 0; i < s.size(); ++i) r[i].path = s[i];
    autoMatch(v, r);
    return r;
}
static void put(const fs::path& p, const char* t) { std::ofstream(p, std::ios::binary) << t; }
static std::string get(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

static void testParse() {
    EP(L"Show.S02E05.1080p.WEB-DL.DDP5.1.H.264-GRP.mkv", 2, 50);
    EP(L"Show.S01E01-E02.mkv", 1, 10);
    EP(L"show 1x07.avi", 1, 70);
    EP(L"[Sub] Title - 03 (1920x1080 HEVC 10bit AAC) [ABCD1234].mkv", -1, 30);
    EP(L"[Sub] Title - 03v2 [1080p].mkv", -1, 30);
    EP(L"[Sub][Title][12.5][1080p].mkv", -1, 125);
    EP(L"[Sub] Title S2 - 05 [720p].mkv", 2, 50);
    EP(L"Title 2nd Season - 05.mkv", 2, 50);
    EP(L"드라마 시즌2 3화.smi", 2, 30);
    EP(L"드라마 2기 11화.smi", 2, 110);
    EP(L"드라마 제12회.smi", -1, 120);
    EP(L"アニメ 第04話.ass", -1, 40);
    EP(L"드라마.E16.END.240105.1080p.mp4", -1, 160);
    EP(L"Title EP08.srt", -1, 80);
    EP(L"Movie Title 2019 07.mkv", -1, 70);
    EP(L"title07.smi", -1, 70);
    EP(L"01. Pilot.srt", -1, 10);
    EP(L"Title OVA 2.mkv", -1, 20, Kind::Ova);
    EP(L"Title SP1.mkv", -1, 10, Kind::Special);
    EP(L"D:/v/Season 3/04.mkv", 3, 40);
    EP(L"D:/v/Season 3/Subs/04.srt", 3, 40);
    EP(L"D:/v/Season 2/Subtitles/kor/04.srt", 2, 40);
    EP(L"Show05.1080p.AV1.mkv", -1, 50);
    EP(L"Show06.2160p.VP9.mkv", -1, 60);
    CHECK(!one(L"Movie.2024.1080p.AV1.mkv"));
    EP(L"제목 \uFF10\uFF15.smi", -1, 50);
    CHECK(!one(L"Movie.2019.1080p.x264.mkv"));

    // 제목에 숫자가 있어도 묶음 안에서 변하는 숫자를 고른다.
    auto g = parseEpisodes({L"86 01 a.mkv", L"86 02 b.mkv", L"86 03 c.mkv"});
    CHECK(g[0]->number == 10 && g[2]->number == 30);
    g = parseEpisodes({L"Show.240105.mkv", L"Show.240112.mkv"});
    CHECK(g[0]->number != g[1]->number);
}

static void testMatch() {
    auto r = match({L"A/Show.S01E01.mkv", L"A/Show.S01E02.mkv", L"A/Show.S01E10.mkv"},
                   {L"A/쇼 10화.smi", L"A/쇼 1화.smi", L"A/쇼 3화.smi"});
    CHECK(r[0].video == 2 && r[1].video == 0 && r[2].video == -1 && !r[2].ambiguous);

    // 시즌이 여러 개인데 자막에 시즌이 없으면 추측하지 않는다.
    r = match({L"A/Show.S01E01.mkv", L"A/Show.S02E01.mkv"}, {L"B/쇼 1화.smi", L"B/쇼 S02E01.smi"});
    CHECK(r[0].video == -1 && r[0].ambiguous && r[1].video == 1);

    // 같은 폴더, 그 다음 제목으로 후보를 좁힌다.
    r = match({L"A/x 01.mkv", L"B/y 01.mkv"}, {L"B/자막 01.srt"});
    CHECK(r[0].video == 1);
    r = match({L"A/Alpha 01.mkv", L"A/Beta 01.mkv"}, {L"A/beta - 01.srt"});
    CHECK(r[0].video == 1);

    r = match({L"A/Movie.2019.mkv"}, {L"A/영화.srt"});
    CHECK(r[0].video == 0);
    r = match({L"A/Show OVA 1.mkv", L"A/Show - 01.mkv"}, {L"A/쇼 1화.srt"});
    CHECK(r[0].video == 1);

    // Season X/Subs 하위 폴더 구조와 NFD/NFC 한글 파일명 매칭
    r = match({L"Show/Season 1/01.mkv", L"Show/Season 2/01.mkv"},
              {L"Show/Season 1/Subs/01.srt", L"Show/Season 2/Subs/01.srt"});
    CHECK(r[0].video == 0 && r[1].video == 1);
    // 자막용이 아닌 상위 폴더 이름은 시즌으로 보지 않는다.
    r = match({L"E:/Video/Show S02E01.mkv", L"E:/Video/Show S02E02.mkv"},
              {L"D:/S1/work/sub/a 01.srt", L"D:/S1/work/sub/a 02.srt"});
    CHECK(r[0].video == 0 && r[1].video == 1);
    // 하나씩만 있어도 시즌을 둘 다 알고 서로 다르면 짝짓지 않는다.
    r = match({L"Show/Season 1/01.mkv"}, {L"Show/Season 2/Subs/01.srt"});
    CHECK(r[0].video == -1);
    r = match({L"Show/Season 1/01.mkv"}, {L"Show/Season 1/Subs/01.srt"});
    CHECK(r[0].video == 0);
    r = match({L"A/\u1112\u1161\u11AB\u1100\u1173\u11AF.mkv"}, {L"A/한글.srt"});
    CHECK(r[0].video == 0);

    std::vector<fs::path> v = {L"A/b10.mkv", L"A/b2.mkv"};
    std::vector<Subtitle> s(2);
    s[0].path = L"A/x.srt";
    s[1].path = L"A/w.srt";
    CHECK(matchInOrder(v, s) == 2 && s[1].video == 1 && s[0].video == 0);

    CHECK(languageSuffix(L"Show.01.ko.forced") == L".ko.forced");
    CHECK(languageSuffix(L"Show.01").empty());
    CHECK(naturalLess(L"2화", L"10화") && !naturalLess(L"10화", L"2화"));
}

static void testFiles() {
    const auto d = fs::temp_directory_path() / (L"subren-test-" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(d);
    const std::vector<fs::path> v = {d / L"V1.mkv", d / L"V2.mkv"};
    auto mk = [&](const wchar_t* n, int video) { Subtitle s; s.path = d / n; s.video = video; return s; };

    put(d / L"a.ko.srt", "a");
    put(d / L"b.ko.srt", "b");
    std::vector<Subtitle> s = {mk(L"a.ko.srt", 0), mk(L"b.ko.srt", 0)};
    plan(v, s, {});
    CHECK(s[0].status == Status::Conflict && s[0].target == d / L"V1.ko.srt");
    s[1].enabled = false;
    plan(v, s, {});
    CHECK(s[0].status == Status::Ready && s[1].status == Status::Excluded);
    put(d / L"V1.ko.srt", "existing");
    plan(v, s, {});
    CHECK(s[0].status == Status::Exists);

    // 덮어쓰기 금지
    std::vector<Op> ops = {{d / L"a.ko.srt", d / L"V1.ko.srt"}};
    execute(ops);
    CHECK(!ops[0].ok && !ops[0].error.empty() && get(d / L"V1.ko.srt") == "existing" && get(d / L"a.ko.srt") == "a");

    // 서로 이름을 맞바꾸고 되돌리기
    put(d / L"V1.srt", "one");
    put(d / L"V2.srt", "two");
    s = {mk(L"V1.srt", 1), mk(L"V2.srt", 0)};
    plan(v, s, {});
    CHECK(s[0].status == Status::Ready && s[1].status == Status::Ready);
    ops = {{s[0].path, s[0].target}, {s[1].path, s[1].target}};
    execute(ops);
    CHECK(ops[0].ok && ops[1].ok && get(d / L"V1.srt") == "two" && get(d / L"V2.srt") == "one");
    auto u = undo(ops);
    CHECK(u.size() == 2 && u[0].ok && u[1].ok && get(d / L"V1.srt") == "one");

    // 비켜나야 할 파일이 막히면 뒤따르는 항목도 막힌다.
    s = {mk(L"V1.srt", 1), mk(L"V2.srt", 0)};
    s[1].enabled = false;
    plan(v, s, {});
    CHECK(s[0].status == Status::Exists);

    // 복사: 원본 유지, 수정된 복사본은 되돌릴 때 지우지 않음
    ops = {{d / L"a.ko.srt", d / L"c1.srt", true}, {d / L"b.ko.srt", d / L"c2.srt", true}};
    execute(ops);
    CHECK(ops[0].ok && ops[1].ok && get(d / L"c1.srt") == "a" && get(d / L"a.ko.srt") == "a");
    put(d / L"c2.srt", "edited");
    u = undo(ops);
    CHECK(u[0].ok && !u[1].ok && !fs::exists(d / L"c1.srt") && get(d / L"c2.srt") == "edited");
    // 원본만 고쳤으면 건드리지 않은 복사본은 지운다.
    ops = {{d / L"a.ko.srt", d / L"c3.srt", true}};
    execute(ops);
    put(d / L"a.ko.srt", "a changed");
    CHECK(undo(ops)[0].ok && !fs::exists(d / L"c3.srt") && get(d / L"a.ko.srt") == "a changed");
    put(d / L"a.ko.srt", "a");

    // 이름 변경 되돌리기: 같은 파일이면 내용을 고쳤어도 되돌리고, 다른 파일로 바뀌었으면 되돌리지 않는다.
    put(d / L"r1.srt", "r1");
    ops = {{d / L"r1.srt", d / L"r2.srt"}};
    execute(ops);
    put(d / L"r2.srt", "r1 edited"); // 같은 파일을 고침
    u = undo(ops);
    CHECK(u[0].ok && get(d / L"r1.srt") == "r1 edited" && !fs::exists(d / L"r2.srt"));
    ops = {{d / L"r1.srt", d / L"r2.srt"}};
    execute(ops);
    fs::remove(d / L"r2.srt");
    put(d / L"r2.srt", "other"); // 다른 파일로 바뀜
    u = undo(ops);
    CHECK(!u[0].ok && !u[0].error.empty() && get(d / L"r2.srt") == "other" && !fs::exists(d / L"r1.srt"));

    // 대소문자만 다른 경우
    put(d / L"v3.srt", "3");
    ops = {{d / L"v3.srt", d / L"V3.srt"}};
    execute(ops);
    CHECK(ops[0].ok && get(d / L"V3.srt") == "3");

    // 체인 이름 변경 (A -> B, B -> C) 및 되돌리기
    put(d / L"chA.srt", "A");
    put(d / L"chB.srt", "B");
    ops = {{d / L"chA.srt", d / L"chB.srt"}, {d / L"chB.srt", d / L"chC.srt"}};
    execute(ops);
    CHECK(ops[0].ok && ops[1].ok && !fs::exists(d / L"chA.srt") && get(d / L"chB.srt") == "A" && get(d / L"chC.srt") == "B");
    u = undo(ops);
    CHECK(u.size() == 2 && u[0].ok && u[1].ok && get(d / L"chA.srt") == "A" && get(d / L"chB.srt") == "B" && !fs::exists(d / L"chC.srt"));
    fs::remove_all(d);
}

static void testCollect() {
    const auto d = fs::temp_directory_path() / (L"subcol-test-" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(d / L"sub" / L"deep");
    put(d / L"a.mkv", "v");
    put(d / L"note.txt", "x");
    put(d / L"sub" / L"deep" / L"a.srt", "s");
    // 상위 폴더를 가리키는 정션이 있어도 반복해서 들어가지 않는다.
    for (const wchar_t* name : {L"loop1", L"loop2"})
        CHECK(_wsystem((L"mklink /J \"" + (d / name).wstring() + L"\" \"" + d.wstring() + L"\" >nul").c_str()) == 0);
    CHECK(collectMedia(d).size() == 2);
    CHECK(collectMedia(d / L"a.mkv").size() == 1 && collectMedia(d / L"note.txt").empty());
    for (const wchar_t* name : {L"loop1", L"loop2"}) RemoveDirectoryW((d / name).c_str());
    fs::remove_all(d);
}

static void testUndoRemaining() {
    const auto d = fs::temp_directory_path() / (L"subrem-test-" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(d);
    put(d / L"a.srt", "a");
    put(d / L"b.srt", "b");
    std::vector<Op> ops = {{d / L"a.srt", d / L"a2.srt"}, {d / L"b.srt", d / L"b2.srt", true}};
    execute(ops);
    put(d / L"a.srt", "blocker"); // 원래 이름이 막혀 있어 되돌리기 실패
    auto left = undoRemaining(ops, undo(ops));
    CHECK(left.size() == 1 && left[0].from == d / L"a.srt" && !fs::exists(d / L"b2.srt"));
    fs::remove(d / L"a.srt");
    left = undoRemaining(left, undo(left)); // 원인을 없애고 다시 시도하면 성공
    CHECK(left.empty() && get(d / L"a.srt") == "a");

    const std::string text = "00:00:01,000 --> 00:00:02,000";
    std::vector<SyncEdit> e(2);
    for (int i = 0; i < 2; ++i) {
        e[i].path = d / (i ? L"b.srt" : L"a.srt");
        e[i].ms = 100;
        put(e[i].path, text.c_str());
    }
    applySync(e);
    put(d / L"a.srt", "edited");
    const auto rest = undoRemaining(e, undoSync(e));
    CHECK(rest.size() == 1 && rest[0].path == d / L"a.srt" && get(d / L"b.srt") == text);
    fs::remove_all(d);
}

static void testAddLanguage() {
    auto target = [](const wchar_t* name, bool keep, const wchar_t* tag) {
        std::vector<Subtitle> s(1);
        s[0].path = name;
        s[0].video = 0;
        plan({L"V1.mkv"}, s, {keep, false, false, tag});
        return s[0].target.wstring();
    };
    CHECK(target(L"a.srt", true, L"") == L"V1.srt");
    CHECK(target(L"a.srt", true, L".ko") == L"V1.ko.srt");
    CHECK(target(L"a.en.srt", true, L".ko") == L"V1.en.srt");
    CHECK(target(L"a.en.srt", false, L".ko") == L"V1.ko.srt");
    CHECK(target(L"a.forced.srt", true, L".ko") == L"V1.ko.forced.srt");
    CHECK(target(L"a.hi.srt", true, L".ko") == L"V1.hi.srt"); // 힌디어
    CHECK(target(L"a.en.hi.srt", true, L".ko") == L"V1.en.hi.srt");
    CHECK(target(L"V1.ko.srt", true, L".ko") == L"V1.ko.srt"); // 다시 실행해도 중복되지 않음
}

static void testVideoPlan() {
    const auto d = fs::temp_directory_path() / (L"subvid-test-" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(d);
    const std::vector<fs::path> v = {d / L"V1.mkv", d / L"V2.mp4", d / L"V3.mkv"};
    for (auto& p : v) put(p, p.stem().string().c_str());
    auto mk = [&](const wchar_t* n, int video) { Subtitle s; s.path = d / n; s.video = video; return s; };

    // 언어 태그만 다른 자막은 같은 이름으로 본다.
    std::vector<Subtitle> s = {mk(L"쇼 1화.ko.srt", 0), mk(L"쇼 1화.en.srt", 0), mk(L"쇼 2화.smi", 1), mk(L"x.smi", -1)};
    auto p = planVideos(v, s);
    CHECK(p[0].status == Status::Ready && p[0].target == d / L"쇼 1화.mkv");
    CHECK(p[1].target == d / L"쇼 2화.mp4" && p[2].status == Status::NoMatch);
    CHECK(s[0].status == Status::Source && s[3].status == Status::NoMatch);

    // 이름이 다른 자막이 섞이면 고르지 않고, 하나를 해제하면 풀린다.
    s = {mk(L"a.srt", 0), mk(L"b.srt", 0)};
    CHECK(planVideos(v, s)[0].status == Status::Mismatch && s[1].status == Status::Mismatch);
    s[1].enabled = false;
    CHECK(planVideos(v, s)[0].target == d / L"a.mkv" && s[1].status == Status::Excluded);

    // 다른 영상과 새 이름이 겹치거나 이미 있는 파일
    s = {mk(L"a.srt", 0), mk(L"a.smi", 2)};
    p = planVideos(v, s);
    CHECK(p[0].status == Status::Conflict && p[2].status == Status::Conflict);
    s = {mk(L"V3.srt", 0), mk(L"V2.srt", 1)};
    p = planVideos(v, s);
    CHECK(p[0].status == Status::Exists && p[1].status == Status::Same);
    fs::remove_all(d);
}

static std::string shift(const wchar_t* name, const std::string& s, int ms) {
    return shiftSubtitle(name, s, ms).data;
}

static void testSync() {
    CHECK(shift(L"a.srt", "1\r\n00:00:59,950 --> 00:59:59,900\r\n12:34 hi\r\n", 100) ==
          "1\r\n00:01:00,050 --> 01:00:00,000\r\n12:34 hi\r\n");
    CHECK(shift(L"a.SRT", "00:00:01,000 --> 00:00:02,000", -100) == "00:00:00,900 --> 00:00:01,900");
    const auto r = shiftSubtitle(L"a.srt", "00:00:00,050 --> 00:00:02,000", -100);
    CHECK(r.data == "00:00:00,000 --> 00:00:01,900" && r.clamped == 1 && r.count == 2);
    CHECK(shift(L"a.vtt", "59:59.950 --> 01:00:01.000 align:start\nA<00:59.000>b", 100) ==
          "01:00:00.050 --> 01:00:01.100 align:start\nA<00:59.100>b");
    // VTT 1자리 분이 시간 자리 올림될 때 2자리 분으로 패딩, 소수 1자리에 +50ms 적용 시 3자리로 확장
    CHECK(shift(L"a.vtt", "9:59.950 --> 10:01.000", 3600000) == "01:09:59.950 --> 01:10:01.000");
    CHECK(shift(L"a.srt", "00:01:02.3 --> 00:01:03.5", 50) == "00:01:02.350 --> 00:01:03.550");
    CHECK(shift(L"a.ass", "Dialogue: 0,0:00:01.95,0:00:03.00,Default,,0,0,0,,Dialogue: 0,0:00:01.00,0:00:02.00, x", 100) ==
          "Dialogue: 0,0:00:02.05,0:00:03.10,Default,,0,0,0,,Dialogue: 0,0:00:01.00,0:00:02.00, x");
    // CP949 바이트와 대소문자, 따옴표, 속성 순서를 그대로 유지
    CHECK(shift(L"a.smi", "<SYNC Start=1000><P Class=KRCC>\xC0\xDA\xB8\xB7\n<sync start=\"2000\" end=\"3000\">\n<SYNC id=1 Start=1500>\n<SYNC End=4000 Class=KRCC Start=3000>", -100) ==
          "<SYNC Start=900><P Class=KRCC>\xC0\xDA\xB8\xB7\n<sync start=\"1900\" end=\"2900\">\n<SYNC id=1 Start=1400>\n<SYNC End=3900 Class=KRCC Start=2900>");
    // SAMI: 따옴표 안의 글자, 주석, 따옴표 안의 '>'는 건드리지 않는다.
    CHECK(shift(L"a.smi", "<SYNC title=\"x start=1000\" Start=2000><!-- <SYNC Start=5000> --><SYNC Class='a>b' End=\"300\" Start=3000>", 100) ==
          "<SYNC title=\"x start=1000\" Start=2100><!-- <SYNC Start=5000> --><SYNC Class='a>b' End=\"400\" Start=3100>");
    // SRT/VTT: 대사 속 시간 모양 글자와 NOTE 블록은 그대로, 큐의 대사 속 글자별 시간만 옮긴다.
    CHECK(shift(L"a.srt", "1\r\n00:00:01,000 --> 00:00:02,000\r\nSee 00:00:05,000 --> 00:00:06,000\r\n", 100) ==
          "1\r\n00:00:01,100 --> 00:00:02,100\r\nSee 00:00:05,000 --> 00:00:06,000\r\n");
    CHECK(shift(L"a.vtt", "WEBVTT\n\nNOTE 00:00:05.000 --> 00:00:06.000 <00:00:05.500>\n\nid\n00:01.000 --> 00:02.000\nA<00:01.500>b\n\n<00:09.000>", 100) ==
          "WEBVTT\n\nNOTE 00:00:05.000 --> 00:00:06.000 <00:00:05.500>\n\nid\n00:01.100 --> 00:02.100\nA<00:01.600>b\n\n<00:09.000>");
    CHECK(shift(L"a.idx", "timestamp: 00:00:01:950, filepos: 000000000", 100) ==
          "timestamp: 00:00:02:050, filepos: 000000000");

    // 사용자 싱크 직접 입력 파서
    CHECK(parseShiftMs(L"+500") == 500 && parseShiftMs(L"-250ms") == -250);
    CHECK(parseShiftMs(L"+1.5s") == 1500 && parseShiftMs(L"-2초") == -2000 && parseShiftMs(L"1.25초") == 1250);
    CHECK(parseShiftMs(L"0") == 0 && parseShiftMs(L"  -0.05s  ") == -50);
    CHECK(!parseShiftMs(L"") && !parseShiftMs(L"abc") && !parseShiftMs(L"100000s"));
    CHECK(!parseShiftMs(L"1.5") && !parseShiftMs(L"2.0")); // 단위 없는 소수
    auto utf16 = [](const std::wstring& w, bool be) {
        std::string s = be ? "\xFE\xFF" : "\xFF\xFE";
        for (wchar_t c : w) {
            const char lo = static_cast<char>(c & 0xFF), hi = static_cast<char>(c >> 8);
            s += be ? hi : lo;
            s += be ? lo : hi;
        }
        return s;
    };
    for (bool be : {false, true})
        CHECK(shift(L"a.smi", utf16(L"<SYNC Start=1000>자막", be), 100) == utf16(L"<SYNC Start=1100>자막", be));
    CHECK(shiftSubtitle(L"a.srt", "no time", 100).count == 0);
    CHECK(canShift(L"a.smi") && !canShift(L"a.sub") && !canShift(L"a.sup"));

    const auto d = fs::temp_directory_path() / (L"subsync-test-" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(d);
    const std::string orig = "00:00:00,050 --> 00:00:02,000", moved = "00:00:00,000 --> 00:00:01,900";
    put(d / L"a.srt", orig.c_str());
    put(d / L"b.srt", "broken");
    std::vector<SyncEdit> e(2);
    e[0].path = d / L"a.srt";
    e[1].path = d / L"b.srt";
    e[0].ms = e[1].ms = -100;
    applySync(e);
    CHECK(e[0].ok && !e[1].ok && get(d / L"a.srt") == moved && get(d / L"b.srt") == "broken");
    auto u = undoSync(e); // 0초로 맞춰진 자막도 원래 값으로 돌아온다
    CHECK(u.size() == 1 && u[0].ok && get(d / L"a.srt") == orig);
    applySync(e);
    put(d / L"a.srt", "edited");
    u = undoSync(e);
    CHECK(!u[0].ok && get(d / L"a.srt") == "edited");

    // 원본 유지: 복사본에만 싱크 적용
    put(d / L"a.srt", orig.c_str());
    std::vector<Op> ops = {{d / L"a.srt", d / L"c.srt", true, false, L"", -100}};
    execute(ops);
    CHECK(ops[0].ok && get(d / L"a.srt") == orig && get(d / L"c.srt") == moved);
    CHECK(undo(ops)[0].ok && !fs::exists(d / L"c.srt"));
    CHECK(std::distance(fs::directory_iterator(d), fs::directory_iterator()) == 2); // 임시 파일이 남지 않음
    fs::remove_all(d);
}

int main() {
    testParse();
    testMatch();
    testFiles();
    testCollect();
    testUndoRemaining();
    testAddLanguage();
    testVideoPlan();
    testSync();
    std::printf(failures ? "%d failure(s)\n" : "all tests passed\n", failures);
    return failures != 0;
}
