// 자막 파일의 시간 정보를 앞뒤로 옮기는 로직
#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace core {

std::wstring errorText(unsigned long code);
bool readFile(const std::filesystem::path& p, std::string& out, std::wstring& err);
// 이미 있는 파일은 건드리지 않고 실패한다.
bool writeNewFile(const std::filesystem::path& p, const std::string& data, std::wstring& err);

// srt, vtt, ass, ssa, smi, idx만 지원한다.
bool canShift(const std::filesystem::path& p);

struct Shifted {
    std::string data;
    int count = 0;   // 옮긴 시간 표기 수
    int clamped = 0; // 0초보다 앞서게 되어 0초로 맞춘 수
};
// 시간 표기 외의 바이트(인코딩, BOM, 줄바꿈)는 그대로 둔다. ms > 0이면 자막이 늦게 나온다.
Shifted shiftSubtitle(const std::filesystem::path& p, const std::string& data, int ms);

struct SyncEdit {
    std::filesystem::path path;
    int ms = 0;
    std::string before, after;
    int clamped = 0;
    bool ok = false;
    std::wstring error;
};
void applySync(std::vector<SyncEdit>& edits);
// 저장한 뒤 다른 곳에서 수정된 파일은 되돌리지 않는다.
std::vector<SyncEdit> undoSync(const std::vector<SyncEdit>& done);

} // namespace core
