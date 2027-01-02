// 자막 파일의 시간 정보를 앞뒤로 옮기는 로직
#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace core {

std::wstring errorText(unsigned long code);
bool readFile(const std::filesystem::path& p, std::string& out, std::wstring& err);
// 이미 있는 파일은 건드리지 않고 실패한다.
bool writeNewFile(const std::filesystem::path& p, const std::string& data, std::wstring& err);

// srt, vtt, ass, ssa, smi, idx만 지원한다.
bool canShift(const std::filesystem::path& p);
// 내용이 바뀌었는지 알아보기 위한 요약값 (FNV-1a 64비트)
uint64_t hashBytes(const std::string& data);
// "+1.5s", "-500ms", "-2초" 같은 사용자 입력을 밀리초로 해석한다.
// 단위가 없으면 밀리초이고, "1.5"처럼 단위 없는 소수는 초와 헷갈리므로 받지 않는다.
std::optional<int> parseShiftMs(const std::wstring& text);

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
    std::string before;
    uint64_t afterHash = 0;
    size_t afterSize = 0;
    int clamped = 0;
    bool ok = false;
    std::wstring error;
};
void applySync(std::vector<SyncEdit>& edits);
// 저장한 뒤 다른 곳에서 수정된 파일은 되돌리지 않는다.
std::vector<SyncEdit> undoSync(const std::vector<SyncEdit>& done);
// undoSync() 결과에서 실패한 것만 골라 원래 작업으로 돌려준다.
std::vector<SyncEdit> undoRemaining(const std::vector<SyncEdit>& done, const std::vector<SyncEdit>& results);

} // namespace core
