#include "sync.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <limits>
#include <regex>

namespace core {
namespace {

namespace fs = std::filesystem;

std::wstring extension(const fs::path& p) {
    auto e = p.extension().wstring();
    for (auto& c : e) c = static_cast<wchar_t>(std::towlower(c));
    return e;
}


// 인코딩을 해석하지 않고 바이트(UTF-16은 2바이트) 하나를 문자 하나로 옮겨 담는다.
// 시간 표기는 모두 ASCII라 이렇게 해도 찾을 수 있고, 나머지 내용은 손실 없이 되돌아간다.
enum class Width { Byte, Utf16LE, Utf16BE };

Width detect(const std::string& s) {
    if (s.size() % 2 == 0 && s.size() >= 2) {
        if (s[0] == '\xFF' && s[1] == '\xFE') return Width::Utf16LE;
        if (s[0] == '\xFE' && s[1] == '\xFF') return Width::Utf16BE;
    }
    return Width::Byte;
}

std::wstring widen(const std::string& s, Width w) {
    std::wstring out;
    auto byte = [&](size_t i) { return static_cast<unsigned char>(s[i]); };
    if (w == Width::Byte) {
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) out += static_cast<wchar_t>(byte(i));
    } else {
        out.reserve(s.size() / 2);
        const size_t hi = w == Width::Utf16LE ? 1 : 0;
        for (size_t i = 0; i + 1 < s.size(); i += 2)
            out += static_cast<wchar_t>(byte(i + hi) << 8 | byte(i + 1 - hi));
    }
    return out;
}

std::string narrow(const std::wstring& s, Width w) {
    std::string out;
    out.reserve(w == Width::Byte ? s.size() : s.size() * 2);
    for (const wchar_t c : s) {
        const char lo = static_cast<char>(c & 0xFF), hi = static_cast<char>(c >> 8);
        if (w == Width::Utf16BE) out += hi;
        out += lo;
        if (w == Width::Utf16LE) out += hi;
    }
    return out;
}

std::wstring padded(long long v, size_t width) {
    auto s = std::to_wstring(v);
    return s.size() < width ? std::wstring(width - s.size(), L'0') + s : s;
}

long long moved(long long t, int ms, Shifted& r) {
    ++r.count;
    t += ms;
    if (t < 0) {
        ++r.clamped;
        t = 0;
    }
    return t;
}

// "1:02:03.45", "02:03.456", "01:02:03,456", "01:02:03:456"를 자릿수와 구분자를 유지하며 옮긴다.
std::wstring shiftClock(const std::wstring& text, int ms, Shifted& r, bool allowExpand) {
    std::vector<long long> value;
    std::vector<size_t> width;
    for (size_t i = 0; i < text.size();) {
        size_t j = i;
        while (j < text.size() && std::iswdigit(text[j])) ++j;
        value.push_back(std::stoll(text.substr(i, j - i)));
        width.push_back(j - i);
        i = j + 1;
    }
    const size_t n = value.size();
    size_t fw = width[n - 1];
    const wchar_t sep = text[text.size() - fw - 1];
    long long unit = fw == 1 ? 100 : fw == 2 ? 10 : 1;
    const bool hasHour = n == 4;
    long long tMs = value[n - 1] * unit + value[n - 2] * 1000 + value[n - 3] * 60000 +
                    (hasHour ? value[0] * 3600000 : 0);
    tMs = moved(tMs, ms, r);
    // 1~2자리 소수 초(예: 00:01:02.3)에 ±50ms를 적용할 때 자릿수가 부족하면 밀리초(3자리)로 확장한다.
    if (allowExpand && fw < 3 && (tMs % unit) != 0) {
        fw = 3;
        unit = 1;
    }
    const long long t = (tMs + unit / 2) / unit;

    const long long perSecond = 1000 / unit, sec = t / perSecond, hour = sec / 3600;
    const size_t minWidth = (!hasHour && hour > 0) ? std::max<size_t>(width[n - 3], 2) : width[n - 3];
    std::wstring out;
    if (hasHour || hour > 0) out = padded(hour, hasHour ? width[0] : 2) + L":";
    return out + padded(sec / 60 % 60, minWidth) + L":" + padded(sec % 60, width[n - 2]) + sep +
           padded(t % perSecond, fw);
}

template <class F>
std::wstring replaceAll(const std::wstring& s, const std::wregex& re, F make) {
    std::wstring out;
    auto last = s.begin();
    for (std::wsregex_iterator it(s.begin(), s.end(), re), end; it != end; ++it) {
        out.append(last, (*it)[0].first);
        out += make(*it);
        last = (*it)[0].second;
    }
    if (last == s.begin()) return s;
    out.append(last, s.end());
    return out;
}

template <class F>
std::wstring mapLines(const std::wstring& s, F&& fn) {
    std::wstring out;
    out.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        size_t end = s.find_first_of(L"\r\n", pos);
        if (end == std::wstring::npos) {
            end = s.size();
        } else if (s[end] == L'\r' && end + 1 < s.size() && s[end + 1] == L'\n') {
            end += 2;
        } else {
            ++end;
        }
        out += fn(s.substr(pos, end - pos));
        pos = end;
    }
    return out;
}

bool matchAsciiPrefix(const std::wstring& s, size_t pos, const wchar_t* lowerPrefix) {
    for (size_t i = 0; lowerPrefix[i]; ++i) {
        if (pos + i >= s.size()) return false;
        const wchar_t c = s[pos + i];
        const wchar_t lc = (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
        if (lc != lowerPrefix[i]) return false;
    }
    return true;
}

bool isDigits(const std::wstring& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

// SAMI의 <SYNC> 태그에서 이름이 정확히 start/end인 속성의 숫자 값만 옮긴다.
// 따옴표 안의 글자(예: title="... start=1000")와 주석 <!-- -->은 그대로 두고,
// 태그의 끝도 따옴표 밖의 '>'로만 판단한다.
std::wstring shiftSmiTags(const std::wstring& s, int ms, Shifted& r) {
    std::wstring out;
    out.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t lt = s.find(L'<', pos);
        if (lt == std::wstring::npos) {
            out.append(s, pos, std::wstring::npos);
            break;
        }
        out.append(s, pos, lt - pos);
        if (s.compare(lt, 4, L"<!--") == 0) {
            const size_t close = s.find(L"-->", lt + 4);
            const size_t end = close == std::wstring::npos ? s.size() : close + 3;
            out.append(s, lt, end - lt);
            pos = end;
            continue;
        }
        if (!matchAsciiPrefix(s, lt, L"<sync") || lt + 5 >= s.size() || !std::iswspace(s[lt + 5])) {
            out += L'<';
            pos = lt + 1;
            continue;
        }
        out.append(s, lt, 5);
        size_t i = lt + 5;
        while (i < s.size() && s[i] != L'>') {
            if (std::iswspace(s[i])) {
                out += s[i++];
                continue;
            }
            const size_t nameStart = i;
            while (i < s.size() && !std::iswspace(s[i]) && s[i] != L'=' && s[i] != L'>') ++i;
            const std::wstring name = s.substr(nameStart, i - nameStart);
            out += name;
            size_t eq = i;
            while (eq < s.size() && std::iswspace(s[eq])) ++eq;
            if (eq >= s.size() || s[eq] != L'=') continue; // 값이 없는 속성
            out.append(s, i, eq + 1 - i);
            i = eq + 1;
            while (i < s.size() && std::iswspace(s[i])) out += s[i++];
            const wchar_t quote = i < s.size() && (s[i] == L'"' || s[i] == L'\'') ? s[i] : 0;
            if (quote) out += s[i++];
            size_t end = i;
            if (quote) {
                end = s.find(quote, i);
                if (end == std::wstring::npos) end = s.size();
            } else {
                while (end < s.size() && !std::iswspace(s[end]) && s[end] != L'>') ++end;
            }
            const std::wstring value = s.substr(i, end - i);
            const bool time = (matchAsciiPrefix(name + L"=", 0, L"start=") || matchAsciiPrefix(name + L"=", 0, L"end=")) &&
                              isDigits(value) && value.size() <= 10;
            out += time ? std::to_wstring(moved(std::stoll(value), ms, r)) : value;
            i = end;
            if (quote && i < s.size()) out += s[i++]; // 닫는 따옴표
        }
        if (i < s.size()) out += s[i++]; // '>'
        pos = i;
    }
    return out;
}

// 임시 파일에 다 쓴 다음 바꿔치기해, 도중에 실패해도 원본이 깨지지 않게 한다.
bool replaceFile(const fs::path& p, const std::string& data, std::wstring& err) {
    static std::atomic<unsigned long> seq{0};
    fs::path temp = p;
    temp += L".sync-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++seq);
    if (!writeNewFile(temp, data, err)) return false;
    if (ReplaceFileW(p.c_str(), temp.c_str(), nullptr, 0, nullptr, nullptr)) return true;
    // NAS/SMB/exFAT/클라우드 동기화 폴더에서는 ReplaceFileW가 실패할 수 있어 MoveFileExW로 폴백한다.
    if (MoveFileExW(temp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    err = errorText(GetLastError());
    // ReplaceFileW는 드물게 원본을 치운 뒤 실패한다. 그때는 임시 파일이 유일한 사본이므로 지우지 않는다.
    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES)
        err += L" (내용이 임시 파일로 남아 있습니다: " + temp.wstring() + L")";
    else
        DeleteFileW(temp.c_str());
    return false;
}

} // namespace

uint64_t hashBytes(const std::string& data) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : data) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::wstring errorText(unsigned long code) {
    wchar_t* buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, reinterpret_cast<wchar_t*>(&buf), 0, nullptr);
    std::wstring s = buf ? buf : L"오류 코드 " + std::to_wstring(code);
    LocalFree(buf);
    while (!s.empty() && std::iswspace(s.back())) s.pop_back();
    return s;
}

bool readFile(const fs::path& p, std::string& out, std::wstring& err) {
    const HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = errorText(GetLastError());
        return false;
    }
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(h, &li) || li.QuadPart < 0 ||
        static_cast<unsigned long long>(li.QuadPart) > (std::numeric_limits<size_t>::max)()) {
        err = errorText(GetLastError());
        CloseHandle(h);
        return false;
    }
    const size_t total = static_cast<size_t>(li.QuadPart);
    out.resize(total);
    size_t offset = 0;
    bool ok = true;
    while (offset < total) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(total - offset, 64 * 1024 * 1024));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + offset, chunk, &got, nullptr)) {
            err = errorText(GetLastError());
            ok = false;
            break;
        }
        if (got == 0) {
            out.resize(offset);
            break;
        }
        offset += got;
    }
    CloseHandle(h);
    return ok;
}

bool writeNewFile(const fs::path& p, const std::string& data, std::wstring& err) {
    const HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = errorText(GetLastError());
        return false;
    }
    size_t offset = 0;
    bool ok = true;
    while (offset < data.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - offset, 64 * 1024 * 1024));
        DWORD written = 0;
        if (!WriteFile(h, data.data() + offset, chunk, &written, nullptr) || written == 0) {
            err = errorText(GetLastError());
            ok = false;
            break;
        }
        offset += written;
    }
    CloseHandle(h);
    if (!ok) DeleteFileW(p.c_str());
    return ok;
}

bool canShift(const fs::path& p) {
    const auto e = extension(p);
    return e == L".srt" || e == L".vtt" || e == L".ass" || e == L".ssa" || e == L".smi" || e == L".idx";
}

std::optional<int> parseShiftMs(const std::wstring& text) {
    size_t a = 0, b = text.size();
    while (a < b && std::iswspace(text[a])) ++a;
    while (b > a && std::iswspace(text[b - 1])) --b;
    if (a == b) return std::nullopt;

    const std::wstring trimmed = text.substr(a, b - a);
    static const std::wregex re(L"^([+-])?\\s*([0-9]+(?:\\.[0-9]+)?|\\.[0-9]+)\\s*(ms|sec|s|초)?$", std::regex::icase);
    std::wsmatch m;
    if (!std::regex_match(trimmed, m, re)) return std::nullopt;

    const double sign = (m[1].matched && m[1].str() == L"-") ? -1.0 : 1.0;
    const std::wstring numStr = m[2].str();
    double val = 0.0;
    try {
        val = std::stod(numStr);
    } catch (...) {
        return std::nullopt;
    }
    std::wstring unit = m[3].matched ? m[3].str() : L"";
    for (auto& c : unit) c = static_cast<wchar_t>(std::towlower(c));

    const bool isSeconds = !unit.empty() && unit != L"ms";
    if (unit.empty() && numStr.find(L'.') != std::wstring::npos) return std::nullopt;

    const double msDouble = sign * val * (isSeconds ? 1000.0 : 1.0);
    constexpr double kMaxMs = 36000000.0; // ±10시간
    if (!std::isfinite(msDouble) || std::fabs(msDouble) > kMaxMs) return std::nullopt;
    return static_cast<int>(std::llround(msDouble));
}

#define CLOCK L"((?:[0-9]{1,3}:)?[0-9]{1,2}:[0-9]{1,2}[,.][0-9]{1,3})"

Shifted shiftSubtitle(const fs::path& p, const std::string& data, int ms) {
    static const std::wregex cue(CLOCK L"([ \\t]*-->[ \\t]*)" CLOCK);
    static const std::wregex inlineTime(L"<" CLOCK L">");
    static const std::wregex ass(
        L"^((?:\\xEF\\xBB\\xBF|\\xFEFF)?[ \\t]*(?:Dialogue|Comment):[^,\\r\\n]{0,40},[ \\t]*)" CLOCK
        L"([ \\t]*,[ \\t]*)" CLOCK,
        std::regex::icase);
    static const std::wregex idx(L"(timestamp:[ \\t]*)([0-9]{1,3}:[0-9]{2}:[0-9]{2}:[0-9]{3})", std::regex::icase);

    Shifted r;
    const auto ext = extension(p);
    const Width w = detect(data);
    auto s = widen(data, w);
    if (ext == L".srt" || ext == L".vtt") {
        // 줄 전체가 "시간 --> 시간 [설정]"인 줄만 시간 줄로 본다. 대사 속의 같은 모양 글자는 그대로 둔다.
        // VTT는 NOTE/STYLE/REGION/WEBVTT 블록을 건너뛰고, 글자별 시간은 큐의 대사 줄에서만 옮긴다.
        static const std::wregex timing(L"[ \\t]*" CLOCK L"[ \\t]*-->[ \\t]*" CLOCK L"(?:[ \\t].*)?");
        const bool isVtt = ext == L".vtt";
        bool blockStart = true, skipBlock = false, inCue = false;
        s = mapLines(s, [&](const std::wstring& line) {
            const size_t eol = line.find_last_not_of(L"\r\n");
            std::wstring text = eol == std::wstring::npos ? L"" : line.substr(0, eol + 1);
            const std::wstring ending = line.substr(text.size());
            size_t start = 0;
            if (!text.empty() && text[0] == 0xFEFF) start = 1;
            else if (text.size() >= 3 && text[0] == 0xEF && text[1] == 0xBB && text[2] == 0xBF) start = 3;
            if (text.find_first_not_of(L" \t", start) == std::wstring::npos) { // 빈 줄이면 블록이 끝난다
                blockStart = true;
                skipBlock = inCue = false;
                return line;
            }
            if (blockStart && isVtt) {
                const size_t k = text.find_first_not_of(L" \t", start);
                for (const wchar_t* word : {L"NOTE", L"STYLE", L"REGION", L"WEBVTT"}) {
                    const size_t n = wcslen(word);
                    if (text.compare(k, n, word) == 0 && (k + n == text.size() || std::iswspace(text[k + n])))
                        skipBlock = true;
                }
            }
            blockStart = false;
            if (skipBlock) return line;
            const std::wstring body = text.substr(start);
            if (std::regex_match(body, timing)) {
                inCue = true;
                return text.substr(0, start) + replaceAll(body, cue, [&](const std::wsmatch& m) {
                    const auto a = shiftClock(m[1], ms, r, true);
                    return a + m[2].str() + shiftClock(m[3], ms, r, true);
                }) + ending;
            }
            if (isVtt && inCue && text.find(L'<') != std::wstring::npos)
                return replaceAll(text, inlineTime, [&](const std::wsmatch& m) {
                    return L"<" + shiftClock(m[1], ms, r, true) + L">";
                }) + ending;
            return line;
        });
    } else if (ext == L".ass" || ext == L".ssa") {
        s = mapLines(s, [&](const std::wstring& line) {
            size_t pos = 0;
            if (line.size() >= 3 && line[0] == 0xEF && line[1] == 0xBB && line[2] == 0xBF) pos = 3;
            else if (!line.empty() && line[0] == 0xFEFF) pos = 1;
            while (pos < line.size() && (line[pos] == L' ' || line[pos] == L'\t')) ++pos;
            if (!matchAsciiPrefix(line, pos, L"dialogue:") && !matchAsciiPrefix(line, pos, L"comment:")) return line;
            return replaceAll(line, ass, [&](const std::wsmatch& m) {
                const auto a = shiftClock(m[2], ms, r, false);
                return m[1].str() + a + m[3].str() + shiftClock(m[4], ms, r, false);
            });
        });
    } else if (ext == L".smi") {
        s = shiftSmiTags(s, ms, r);
    } else if (ext == L".idx") {
        s = mapLines(s, [&](const std::wstring& line) {
            size_t pos = 0;
            while (pos < line.size() && (line[pos] == L' ' || line[pos] == L'\t')) ++pos;
            if (!matchAsciiPrefix(line, pos, L"timestamp:")) return line;
            return replaceAll(line, idx, [&](const std::wsmatch& m) {
                return m[1].str() + shiftClock(m[2], ms, r, false);
            });
        });
    }
    r.data = r.count ? narrow(s, w) : data;
    return r;
}

void applySync(std::vector<SyncEdit>& edits) {
    for (auto& e : edits) {
        e.ok = false;
        e.error.clear();
        if (!readFile(e.path, e.before, e.error)) continue;
        auto r = shiftSubtitle(e.path, e.before, e.ms);
        if (!r.count) {
            e.error = L"시간 정보를 찾지 못했습니다.";
            continue;
        }
        e.afterHash = hashBytes(r.data);
        e.afterSize = r.data.size();
        e.clamped = r.clamped;
        e.ok = replaceFile(e.path, r.data, e.error);
    }
}

std::vector<SyncEdit> undoSync(const std::vector<SyncEdit>& done) {
    std::vector<SyncEdit> result;
    for (const auto& d : done) {
        if (!d.ok) continue;
        SyncEdit e;
        e.path = d.path;
        e.ms = -d.ms;
        std::string current;
        if (readFile(e.path, current, e.error)) {
            if (current.size() != d.afterSize || hashBytes(current) != d.afterHash)
                e.error = L"저장한 뒤 내용이 바뀌어 되돌리지 않았습니다.";
            else e.ok = replaceFile(e.path, d.before, e.error);
        }
        result.push_back(std::move(e));
    }
    return result;
}

std::vector<SyncEdit> undoRemaining(const std::vector<SyncEdit>& done, const std::vector<SyncEdit>& results) {
    std::vector<SyncEdit> left;
    for (const auto& d : done)
        if (d.ok && std::any_of(results.begin(), results.end(),
                                [&](auto& x) { return !x.ok && x.path == d.path; }))
            left.push_back(d);
    return left;
}

} // namespace core
