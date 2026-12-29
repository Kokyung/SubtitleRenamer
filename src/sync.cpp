#include "sync.h"

#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <iterator>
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
        const size_t hi = w == Width::Utf16LE ? 1 : 0;
        for (size_t i = 0; i + 1 < s.size(); i += 2)
            out += static_cast<wchar_t>(byte(i + hi) << 8 | byte(i + 1 - hi));
    }
    return out;
}

std::string narrow(const std::wstring& s, Width w) {
    std::string out;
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
std::wstring shiftClock(const std::wstring& text, int ms, Shifted& r) {
    std::vector<long long> value;
    std::vector<size_t> width;
    for (size_t i = 0; i < text.size();) {
        size_t j = i;
        while (j < text.size() && std::iswdigit(text[j])) ++j;
        value.push_back(std::stoll(text.substr(i, j - i)));
        width.push_back(j - i);
        i = j + 1;
    }
    const size_t n = value.size(), fw = width[n - 1];
    const wchar_t sep = text[text.size() - fw - 1];
    const long long unit = fw == 1 ? 100 : fw == 2 ? 10 : 1;
    const bool hasHour = n == 4;
    long long t = value[n - 1] * unit + value[n - 2] * 1000 + value[n - 3] * 60000 +
                  (hasHour ? value[0] * 3600000 : 0);
    t = moved(t, ms, r) / unit;

    const long long perSecond = 1000 / unit, sec = t / perSecond, hour = sec / 3600;
    std::wstring out;
    if (hasHour || hour > 0) out = padded(hour, hasHour ? width[0] : 2) + L":";
    return out + padded(sec / 60 % 60, width[n - 3]) + L":" + padded(sec % 60, width[n - 2]) + sep +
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
    out.append(last, s.end());
    return out;
}

// 임시 파일에 다 쓴 다음 바꿔치기해, 도중에 실패해도 원본이 깨지지 않게 한다.
bool replaceFile(const fs::path& p, const std::string& data, std::wstring& err) {
    fs::path temp = p;
    temp += L".sync-" + std::to_wstring(GetCurrentProcessId());
    if (!writeNewFile(temp, data, err)) return false;
    if (ReplaceFileW(p.c_str(), temp.c_str(), nullptr, 0, nullptr, nullptr)) return true;
    err = errorText(GetLastError());
    DeleteFileW(temp.c_str());
    return false;
}

} // namespace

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
    std::ifstream f(p, std::ios::binary);
    if (f) out.assign(std::istreambuf_iterator<char>(f), {});
    if (f && !f.bad()) return true;
    err = L"파일을 읽을 수 없습니다.";
    return false;
}

bool writeNewFile(const fs::path& p, const std::string& data, std::wstring& err) {
    const HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = errorText(GetLastError());
        return false;
    }
    DWORD written = 0;
    const DWORD size = static_cast<DWORD>(data.size());
    const bool ok = WriteFile(h, data.data(), size, &written, nullptr) && written == size;
    if (!ok) err = errorText(GetLastError());
    CloseHandle(h);
    if (!ok) DeleteFileW(p.c_str());
    return ok;
}

bool canShift(const fs::path& p) {
    const auto e = extension(p);
    return e == L".srt" || e == L".vtt" || e == L".ass" || e == L".ssa" || e == L".smi" || e == L".idx";
}

#define CLOCK L"((?:[0-9]{1,3}:)?[0-9]{1,2}:[0-9]{1,2}[,.][0-9]{1,3})"

Shifted shiftSubtitle(const fs::path& p, const std::string& data, int ms) {
    static const std::wregex cue(CLOCK L"([ \\t]*-->[ \\t]*)" CLOCK);
    static const std::wregex inlineTime(L"<" CLOCK L">");
    static const std::wregex ass(L"((?:Dialogue|Comment):[^,\\r\\n]{0,40},[ \\t]*)" CLOCK L"([ \\t]*,[ \\t]*)" CLOCK);
    static const std::wregex smi(
        L"(<sync\\s+start\\s*=\\s*[\"']?)([0-9]{1,10})(?:([\"']?\\s+end\\s*=\\s*[\"']?)([0-9]{1,10}))?",
        std::regex::icase);
    static const std::wregex idx(L"(timestamp:[ \\t]*)([0-9]{1,3}:[0-9]{2}:[0-9]{2}:[0-9]{3})");

    Shifted r;
    const auto ext = extension(p);
    const Width w = detect(data);
    auto s = widen(data, w);
    if (ext == L".srt" || ext == L".vtt") {
        s = replaceAll(s, cue, [&](const std::wsmatch& m) {
            const auto a = shiftClock(m[1], ms, r);
            return a + m[2].str() + shiftClock(m[3], ms, r);
        });
        if (ext == L".vtt") // 노래방 자막의 글자별 시간
            s = replaceAll(s, inlineTime, [&](const std::wsmatch& m) {
                return L"<" + shiftClock(m[1], ms, r) + L">";
            });
    } else if (ext == L".ass" || ext == L".ssa") {
        s = replaceAll(s, ass, [&](const std::wsmatch& m) {
            const auto a = shiftClock(m[2], ms, r);
            return m[1].str() + a + m[3].str() + shiftClock(m[4], ms, r);
        });
    } else if (ext == L".smi") {
        s = replaceAll(s, smi, [&](const std::wsmatch& m) {
            auto out = m[1].str() + std::to_wstring(moved(std::stoll(m[2]), ms, r));
            if (m[4].matched) out += m[3].str() + std::to_wstring(moved(std::stoll(m[4]), ms, r));
            return out;
        });
    } else if (ext == L".idx") {
        s = replaceAll(s, idx, [&](const std::wsmatch& m) { return m[1].str() + shiftClock(m[2], ms, r); });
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
        e.after = std::move(r.data);
        e.clamped = r.clamped;
        e.ok = replaceFile(e.path, e.after, e.error);
    }
}

std::vector<SyncEdit> undoSync(const std::vector<SyncEdit>& done) {
    std::vector<SyncEdit> result;
    for (const auto& d : done) {
        if (!d.ok) continue;
        SyncEdit e;
        e.path = d.path;
        e.ms = -d.ms;
        if (readFile(e.path, e.before, e.error)) {
            if (e.before != d.after) e.error = L"저장한 뒤 내용이 바뀌어 되돌리지 않았습니다.";
            else e.ok = replaceFile(e.path, d.before, e.error);
        }
        result.push_back(std::move(e));
    }
    return result;
}

} // namespace core
