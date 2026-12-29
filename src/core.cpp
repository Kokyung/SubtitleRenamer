#include "core.h"
#include "sync.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cwctype>
#include <iterator>
#include <map>
#include <regex>
#include <set>

namespace core {
namespace {

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

// 전각 숫자, 자모가 분리된 한글(macOS) 등을 통일한 뒤 소문자로 만든다.
std::wstring normalize(const std::wstring& s) {
    if (s.empty()) return s;
    int n = NormalizeString(NormalizationKC, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return lower(s);
    std::wstring out(n, L'\0');
    n = NormalizeString(NormalizationKC, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    if (n <= 0) return lower(s);
    out.resize(n);
    return lower(out);
}

// 아래 정규식은 모두 소문자로 정규화된 문자열에 적용한다.
#define PRE L"(?:^|[^a-z0-9])"
#define POST L"(?![a-z0-9])"
#define NUM L"([0-9]{1,4})(\\.5(?![0-9]))?(?:v[0-9])?"

std::wstring stripNoise(std::wstring s) {
    static const std::array<std::wregex, 9> noise = {
        std::wregex(L"[\\[(][0-9a-f]{8}[\\])]"),                        // CRC
        std::wregex(L"[0-9]{3,4}x[0-9]{3,4}"),                          // 1920x1080
        std::wregex(L"(^|[^0-9a-z])(?:[0-9]{3,4}[pi]|[248]k)(?:[0-9]{2,3})?" POST),
        std::wregex(L"[xh][ .]?26[456]"),
        std::wregex(L"(^|[^0-9a-z])(?:(?:8|10|12)[ -]?bits?|hi10p?|mp[34]|[0-9.]{2,6} ?fps)" POST),
        std::wregex(L"(^|[^0-9a-z])(?:aac|e-?ac-?3|ac-?3|ddp?\\+?|flac|dts(?:-hd)?|truehd|ma|opus)[ .]?(?:[0-9]\\.[0-9])?" POST),
        std::wregex(L"(^|[^0-9a-z])[257]\\.[01](?:ch)?" POST),
        std::wregex(L"(^|[^0-9a-z])(?:19|20)[0-9]{2}" POST),            // 연도
        std::wregex(L"(^|[^0-9a-z])hdr10\\+?"),
    };
    for (const auto& re : noise) s = std::regex_replace(s, re, L"$1 ");
    return s;
}

std::optional<int> findSeason(const std::wstring& s) {
    static const std::array<std::wregex, 3> res = {
        std::wregex(PRE L"(?:season|시즌|s)[ ._]*([0-9]{1,2})" POST),
        std::wregex(PRE L"([0-9]{1,2})(?:st|nd|rd|th)[ ._]+season"),
        std::wregex(PRE L"([0-9]{1,2}) ?(?:기|시즌)(?=$|[ ._\\-\\[\\]()])"),
    };
    std::wsmatch m;
    for (const auto& re : res)
        if (std::regex_search(s, m, re)) return std::stoi(m[1]);
    return std::nullopt;
}

std::wstring stripSeason(std::wstring s) {
    static const std::wregex re(
        L"(^|[^a-z0-9])(?:(?:season|시즌|s)[ ._]*[0-9]{1,2}" POST
        L"|[0-9]{1,2}(?:st|nd|rd|th)[ ._]+season|[0-9]{1,2} ?(?:기|시즌)(?=$|[ ._\\-\\[\\]()]))");
    return std::regex_replace(s, re, L"$1 ");
}

int number(const std::wsmatch& m, size_t i) {
    return std::stoi(m[i]) * 10 + (m[i + 1].matched ? 5 : 0);
}

std::optional<Episode> parseExplicit(const std::wstring& s) {
    static const std::wregex se(PRE L"s([0-9]{1,2})[ ._-]*e(?:p)?[ ._]*" NUM);
    static const std::wregex nx(PRE L"([0-9]{1,2})x([0-9]{2,3})()" POST);
    static const std::wregex special(
        PRE L"(ova|oad|sp|스페셜|ncop|nced)[ ._-]*(?:([0-9]{1,2})(?:v[0-9])?)?" POST);
    static const std::wregex ep(PRE L"(?:episode|ep|e|#|제|第)[ ._]*" NUM L"(?![0-9a-df-z])");
    static const std::wregex hwa(L"(?:^|[^0-9.])" NUM L" ?(?:화|회|話|话|集)");

    std::wsmatch m;
    Episode e;
    e.isExplicit = true;
    if (std::regex_search(s, m, se)) {
        e.season = std::stoi(m[1]);
        e.number = number(m, 2);
        return e;
    }
    if (std::regex_search(s, m, nx)) {
        e.season = std::stoi(m[1]);
        e.number = std::stoi(m[2]) * 10;
        return e;
    }
    e.season = findSeason(s);
    if (std::regex_search(s, m, special)) {
        const std::wstring k = m[1];
        // 번호 없는 "sp"는 우연히 들어간 글자일 수 있어 무시한다.
        if (m[2].matched || k != L"sp") {
            e.kind = k == L"ncop" ? Kind::Opening
                   : k == L"nced" ? Kind::Ending
                   : (k == L"ova" || k == L"oad") ? Kind::Ova : Kind::Special;
            e.number = m[2].matched ? std::stoi(m[2]) * 10 : 10;
            return e;
        }
    }
    if (std::regex_search(s, m, hwa) || std::regex_search(s, m, ep)) {
        e.number = number(m, 1);
        return e;
    }
    return std::nullopt;
}

constexpr size_t kRules = 6;
using Weak = std::array<std::optional<int>, kRules>;

// 표기가 모호한 이름에서 회차 후보를 규칙별로 뽑는다. 앞쪽 규칙이 우선.
Weak weakCandidates(const std::wstring& s) {
    static const std::wregex dash(L"(?:^|[ _])-[ _]*" NUM POST);
    static const std::wregex leading(L"^[ \\[(]*" NUM POST);
    static const std::wregex bracket(L"[\\[(] *" NUM L"(?: *(?:end|fin))? *[\\])]");
    static const std::wregex standalone(L"(^|[^a-z0-9])" NUM POST);
    static const std::wregex digits(L"([0-9]+)");
    static const std::wregex date(L"(?:^|[^0-9])([0-9]{8}|[0-9]{6})(?![0-9])");

    Weak w;
    std::wsmatch m;
    if (std::regex_search(s, m, dash)) w[0] = number(m, 1);
    if (std::regex_search(s, m, leading)) w[1] = number(m, 1);
    if (std::regex_search(s, m, bracket)) w[2] = number(m, 1);
    for (std::wsregex_iterator it(s.begin(), s.end(), standalone), end; it != end; ++it)
        w[3] = number(*it, 2);
    for (std::wsregex_iterator it(s.begin(), s.end(), digits), end; it != end; ++it)
        if ((*it)[1].length() <= 4) w[4] = std::stoi((*it)[1]) * 10;
    if (std::regex_search(s, m, date)) w[5] = std::stoi(m[1]) * 10;
    return w;
}

std::set<std::wstring> titleWords(const fs::path& p) {
    std::set<std::wstring> words;
    std::wstring cur;
    for (wchar_t c : stripNoise(normalize(p.stem().wstring())) + L" ") {
        if (std::iswalpha(c)) cur += c;
        else {
            if (cur.size() >= 2) words.insert(cur);
            cur.clear();
        }
    }
    return words;
}

bool pathExists(const fs::path& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

// 대상이 이미 있으면 실패한다 (MOVEFILE_REPLACE_EXISTING을 쓰지 않음).
bool moveFile(const fs::path& a, const fs::path& b, std::wstring& err) {
    if (MoveFileExW(a.c_str(), b.c_str(), MOVEFILE_COPY_ALLOWED)) return true;
    err = errorText(GetLastError());
    return false;
}

// 복사본이 만들어졌을 때의 내용 그대로인지 확인한다.
bool isUntouchedCopy(const fs::path& copy, const fs::path& original, int shiftMs) {
    std::string a, b;
    std::wstring err;
    if (!readFile(copy, a, err) || !readFile(original, b, err)) return false;
    return a == (shiftMs ? shiftSubtitle(original, b, shiftMs).data : b);
}

bool copyShifted(const fs::path& from, const fs::path& to, int shiftMs, std::wstring& err) {
    std::string data;
    if (!readFile(from, data, err)) return false;
    const auto r = shiftSubtitle(from, data, shiftMs);
    if (!r.count) {
        err = L"시간 정보를 찾지 못해 싱크를 옮길 수 없습니다.";
        return false;
    }
    return writeNewFile(to, r.data, err);
}

// ".forced.sdh"처럼 언어가 아닌 표시로만 이루어졌으면 false
bool hasLanguage(const std::wstring& suffix) {
    static const std::set<std::wstring> flags = {L"forced", L"sdh", L"cc", L"default"};
    for (size_t i = 0; i < suffix.size();) {
        const size_t end = std::min(suffix.find(L'.', i + 1), suffix.size());
        if (!flags.count(lower(suffix.substr(i + 1, end - i - 1)))) return true;
        i = end;
    }
    return false;
}

struct Entry {
    const fs::path* path;
    const fs::path* target;
    Status* status;
};

// Ready인 항목 중 새 이름이 서로 겹치거나 기존 파일과 부딪치는 것을 걸러 낸다.
// 이미 이름이 맞는 항목(Same)도 그 이름을 차지하므로 함께 넘겨야 한다.
void resolveCollisions(const std::vector<Entry>& entries, bool copy) {
    std::map<std::wstring, int> targets;
    for (const auto& e : entries) ++targets[pathKey(*e.target)];
    for (const auto& e : entries)
        if (*e.status == Status::Ready && targets[pathKey(*e.target)] > 1) *e.status = Status::Conflict;

    // 대상 이름을 쓰는 파일이 이번에 함께 비켜나는 경우만 허용한다.
    // 막힌 항목은 제자리에 남아 다른 항목을 다시 막으므로 변화가 없을 때까지 반복한다.
    for (bool changed = true; changed;) {
        changed = false;
        std::set<std::wstring> leaving;
        if (!copy)
            for (const auto& e : entries)
                if (*e.status == Status::Ready) leaving.insert(pathKey(*e.path));
        for (const auto& e : entries) {
            if (*e.status != Status::Ready) continue;
            const auto key = pathKey(*e.target);
            const bool caseOnly = !copy && key == pathKey(*e.path);
            if (!caseOnly && !leaving.count(key) && pathExists(*e.target)) {
                *e.status = Status::Exists;
                changed = true;
            }
        }
    }
}

} // namespace

FileType classify(const fs::path& p) {
    static const std::set<std::wstring> video = {
        L".mkv", L".mp4", L".avi", L".mov", L".wmv", L".m4v", L".ts", L".m2ts", L".webm",
        L".flv", L".mpg", L".mpeg", L".tp", L".ogm", L".rmvb"};
    static const std::set<std::wstring> sub = {
        L".srt", L".smi", L".ass", L".ssa", L".sub", L".idx", L".vtt", L".sup", L".ttml"};
    const auto ext = lower(p.extension().wstring());
    return video.count(ext) ? FileType::Video : sub.count(ext) ? FileType::Subtitle : FileType::Other;
}

std::wstring pathKey(const fs::path& p) { return lower(p.lexically_normal().wstring()); }

bool naturalLess(const std::wstring& a, const std::wstring& b) {
    size_t i = 0, j = 0;
    auto digit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
    while (i < a.size() && j < b.size()) {
        if (digit(a[i]) && digit(b[j])) {
            while (i < a.size() && a[i] == L'0') ++i;
            while (j < b.size() && b[j] == L'0') ++j;
            const size_t si = i, sj = j;
            while (i < a.size() && digit(a[i])) ++i;
            while (j < b.size() && digit(b[j])) ++j;
            if (i - si != j - sj) return i - si < j - sj;
            const int c = a.compare(si, i - si, b, sj, j - sj);
            if (c) return c < 0;
        } else {
            const auto x = std::towlower(a[i++]), y = std::towlower(b[j++]);
            if (x != y) return x < y;
        }
    }
    return a.size() - i < b.size() - j;
}

std::wstring languageSuffix(const std::wstring& stem) {
    static const std::set<std::wstring> tags = {
        L"ko", L"kor", L"korean", L"kr", L"en", L"eng", L"english", L"ja", L"jp", L"jpn", L"japanese",
        L"zh", L"chi", L"zho", L"chs", L"cht", L"zh-cn", L"zh-tw", L"zh-hans", L"zh-hant", L"sc", L"tc",
        L"es", L"spa", L"fr", L"fre", L"fra", L"de", L"ger", L"deu", L"it", L"ita", L"pt", L"por",
        L"pt-br", L"ru", L"rus", L"vi", L"vie", L"th", L"tha", L"id", L"ind", L"ar", L"ara",
        L"ko-kr", L"en-us", L"en-gb", L"ja-jp", L"forced", L"sdh", L"cc", L"hi", L"default"};
    size_t end = stem.size();
    while (end > 0) {
        const size_t dot = stem.rfind(L'.', end - 1);
        if (dot == std::wstring::npos || dot == 0) break;
        if (!tags.count(lower(stem.substr(dot + 1, end - dot - 1)))) break;
        end = dot;
    }
    return stem.substr(end);
}

std::vector<std::optional<Episode>> parseEpisodes(const std::vector<fs::path>& files) {
    std::vector<std::optional<Episode>> out(files.size());
    std::vector<Weak> weak(files.size());
    std::array<std::set<int>, kRules> distinct;

    for (size_t i = 0; i < files.size(); ++i) {
        const auto s = stripNoise(normalize(files[i].stem().wstring()));
        out[i] = parseExplicit(s);
        if (!out[i]) {
            weak[i] = weakCandidates(stripSeason(s));
            for (size_t r = 0; r < kRules; ++r)
                if (weak[i][r]) distinct[r].insert(*weak[i][r]);
            if (std::any_of(weak[i].begin(), weak[i].end(), [](auto& v) { return v.has_value(); })) {
                out[i] = Episode{};
                out[i]->season = findSeason(s);
            }
        }
        // 이름에 시즌이 없으면 "Season 2" 같은 폴더 이름을 참고한다.
        if (out[i] && !out[i]->season)
            out[i]->season = findSeason(normalize(files[i].parent_path().filename().wstring()));
    }

    size_t best = 0;
    for (size_t r = 1; r < kRules; ++r)
        if (distinct[r].size() > distinct[best].size()) best = r;
    for (size_t i = 0; i < files.size(); ++i) {
        if (!out[i] || out[i]->isExplicit) continue;
        auto v = weak[i][best];
        for (size_t r = 0; r < kRules && !v; ++r) v = weak[i][r];
        out[i]->number = *v;
    }
    return out;
}

void autoMatch(const std::vector<fs::path>& videos, std::vector<Subtitle>& subs) {
    std::vector<fs::path> subPaths;
    for (const auto& s : subs) {
        // 언어 태그는 회차 인식에 방해가 되지 않게 떼고 넘긴다.
        const auto stem = s.path.stem().wstring();
        subPaths.push_back(s.path.parent_path() /
            (stem.substr(0, stem.size() - languageSuffix(stem).size()) + s.path.extension().wstring()));
    }
    const auto ve = parseEpisodes(videos);
    const auto se = parseEpisodes(subPaths);

    std::map<std::pair<Kind, int>, std::vector<int>> byEpisode;
    std::multimap<std::wstring, int> byStem;
    std::vector<std::set<std::wstring>> words;
    for (size_t i = 0; i < videos.size(); ++i) {
        if (ve[i]) byEpisode[{ve[i]->kind, ve[i]->number}].push_back(static_cast<int>(i));
        byStem.emplace(lower(videos[i].stem().wstring()), static_cast<int>(i));
        words.push_back(titleWords(videos[i]));
    }

    for (size_t i = 0; i < subs.size(); ++i) {
        auto& s = subs[i];
        if (s.manual) continue;
        s.video = -1;
        s.ambiguous = false;

        std::vector<int> cand;
        // pred를 만족하는 후보가 하나라도 있으면 그것만 남긴다.
        auto prefer = [&cand](auto pred) {
            std::vector<int> kept;
            std::copy_if(cand.begin(), cand.end(), std::back_inserter(kept), pred);
            if (!kept.empty()) cand = std::move(kept);
        };

        for (const auto& stem : {s.path.stem().wstring(), subPaths[i].stem().wstring()}) {
            const auto [lo, hi] = byStem.equal_range(lower(stem));
            for (auto it = lo; it != hi; ++it) cand.push_back(it->second);
            if (!cand.empty()) break;
        }
        if (cand.empty() && se[i]) {
            const auto it = byEpisode.find({se[i]->kind, se[i]->number});
            if (it != byEpisode.end())
                for (int v : it->second)
                    if (!ve[v]->season || !se[i]->season || ve[v]->season == se[i]->season) cand.push_back(v);
            if (se[i]->season) prefer([&](int v) { return ve[v]->season == se[i]->season; });
        }
        if (cand.empty() && videos.size() == 1 && subs.size() == 1 &&
            !(se[i] && se[i]->isExplicit && ve[0] && ve[0]->isExplicit))
            cand.push_back(0); // 영화처럼 하나씩만 있는 경우

        if (cand.size() > 1) {
            const auto dir = pathKey(s.path.parent_path());
            prefer([&](int v) { return pathKey(videos[v].parent_path()) == dir; });
        }
        if (cand.size() > 1) {
            const auto mine = titleWords(subPaths[i]);
            auto score = [&](int v) {
                return std::count_if(mine.begin(), mine.end(), [&](auto& w) { return words[v].count(w) > 0; });
            };
            std::ptrdiff_t top = 0;
            for (int v : cand) top = std::max<std::ptrdiff_t>(top, score(v));
            prefer([&](int v) { return score(v) == top; });
        }
        if (cand.size() == 1) s.video = cand[0];
        else s.ambiguous = cand.size() > 1;
    }
}

int matchInOrder(const std::vector<fs::path>& videos, std::vector<Subtitle>& subs) {
    std::set<int> used;
    std::vector<Subtitle*> open;
    for (auto& s : subs) {
        if (s.video >= 0) used.insert(s.video);
        else if (s.enabled) open.push_back(&s);
    }
    std::vector<int> free;
    for (int i = 0; i < static_cast<int>(videos.size()); ++i)
        if (!used.count(i)) free.push_back(i);
    std::sort(free.begin(), free.end(),
              [&](int a, int b) { return naturalLess(videos[a].wstring(), videos[b].wstring()); });
    std::sort(open.begin(), open.end(),
              [](auto* a, auto* b) { return naturalLess(a->path.wstring(), b->path.wstring()); });
    const size_t n = std::min(free.size(), open.size());
    for (size_t i = 0; i < n; ++i) {
        open[i]->video = free[i];
        open[i]->manual = true;
        open[i]->ambiguous = false;
    }
    return static_cast<int>(n);
}

void plan(const std::vector<fs::path>& videos, std::vector<Subtitle>& subs, const Options& opt) {
    std::vector<Entry> entries;
    for (auto& s : subs) {
        s.target.clear();
        if (s.video < 0) {
            s.status = s.ambiguous ? Status::Ambiguous : Status::NoMatch;
            continue;
        }
        const auto& v = videos[s.video];
        auto suffix = opt.keepLanguage ? languageSuffix(s.path.stem().wstring()) : L"";
        if (!hasLanguage(suffix)) suffix = opt.addLanguage + suffix;
        s.target = (opt.toVideoFolder ? v.parent_path() : s.path.parent_path()) /
                   (v.stem().wstring() + suffix + s.path.extension().wstring());
        s.status = !s.enabled ? Status::Excluded
                 : s.target == s.path ? Status::Same : Status::Ready;
        if (s.enabled) entries.push_back({&s.path, &s.target, &s.status});
    }

    resolveCollisions(entries, opt.copy);
}

std::vector<VideoPlan> planVideos(const std::vector<fs::path>& videos, std::vector<Subtitle>& subs) {
    std::vector<VideoPlan> plans(videos.size());
    std::vector<std::wstring> names(videos.size());
    for (auto& s : subs) {
        s.target.clear();
        if (s.video < 0) {
            s.status = s.ambiguous ? Status::Ambiguous : Status::NoMatch;
            continue;
        }
        s.status = s.enabled ? Status::Source : Status::Excluded;
        if (!s.enabled) continue;
        const auto stem = s.path.stem().wstring();
        const auto name = stem.substr(0, stem.size() - languageSuffix(stem).size());
        auto& p = plans[s.video];
        if (names[s.video].empty()) {
            names[s.video] = name;
            p.status = Status::Ready;
        } else if (lower(names[s.video]) != lower(name)) {
            p.status = Status::Mismatch;
        }
    }
    for (auto& s : subs)
        if (s.status == Status::Source && plans[s.video].status == Status::Mismatch) s.status = Status::Mismatch;

    std::vector<Entry> entries;
    for (size_t i = 0; i < videos.size(); ++i) {
        auto& p = plans[i];
        if (p.status != Status::Ready) continue;
        p.target = videos[i].parent_path() / (names[i] + videos[i].extension().wstring());
        if (p.target == videos[i]) p.status = Status::Same;
        entries.push_back({&videos[i], &p.target, &p.status});
    }
    resolveCollisions(entries, false);
    return plans;
}

void execute(std::vector<Op>& ops) {
    std::set<std::wstring> dests;
    for (const auto& o : ops) dests.insert(pathKey(o.to));

    // 다른 작업의 대상이 되는 원본은 먼저 임시 이름으로 비켜 둔다.
    struct Parked { size_t op; fs::path temp; };
    std::vector<Parked> parked;
    std::vector<size_t> direct;
    for (size_t i = 0; i < ops.size(); ++i) {
        auto& o = ops[i];
        o.ok = false;
        o.error.clear();
        if (o.copy || !dests.count(pathKey(o.from)) || pathKey(o.from) == pathKey(o.to)) {
            direct.push_back(i);
            continue;
        }
        fs::path temp = o.from;
        temp += L".renaming-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(i);
        if (moveFile(o.from, temp, o.error)) parked.push_back({i, temp});
    }
    for (const auto& p : parked) {
        auto& o = ops[p.op];
        o.ok = moveFile(p.temp, o.to, o.error);
        if (std::wstring e; !o.ok && !moveFile(p.temp, o.from, e))
            o.error += L" (파일이 임시 이름으로 남아 있습니다: " + p.temp.wstring() + L")";
    }
    for (size_t i : direct) {
        auto& o = ops[i];
        if (o.copy && o.shiftMs) {
            o.ok = copyShifted(o.from, o.to, o.shiftMs, o.error);
        } else if (o.copy) {
            o.ok = CopyFileW(o.from.c_str(), o.to.c_str(), TRUE) != 0;
            if (!o.ok) o.error = errorText(GetLastError());
        } else {
            o.ok = moveFile(o.from, o.to, o.error);
        }
    }
}

std::vector<Op> undo(const std::vector<Op>& done) {
    std::vector<Op> moves, result;
    for (const auto& o : done) {
        if (!o.ok) continue;
        Op r{o.to, o.from, o.copy, false, L"", o.shiftMs};
        if (!o.copy) {
            moves.push_back(r);
            continue;
        }
        if (!isUntouchedCopy(o.to, o.from, o.shiftMs)) r.error = L"복사한 뒤 내용이 바뀌어 지우지 않았습니다.";
        else if (DeleteFileW(o.to.c_str())) r.ok = true;
        else r.error = errorText(GetLastError());
        result.push_back(r);
    }
    execute(moves);
    result.insert(result.end(), moves.begin(), moves.end());
    return result;
}

} // namespace core
