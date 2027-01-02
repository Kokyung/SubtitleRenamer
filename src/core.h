// 회차 인식, 영상-자막 매칭, 이름 변경 로직 (UI와 무관)
#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace core {
namespace fs = std::filesystem;

enum class Kind { Episode, Ova, Special, Opening, Ending };

struct Episode {
    Kind kind = Kind::Episode;
    std::optional<int> season;
    int number = 0;         // 회차 x 10 (12.5화 -> 125)
    bool isExplicit = false; // S01E02, 2화처럼 표기가 명확한 경우
};

enum class FileType { Other, Video, Subtitle };
FileType classify(const fs::path& p);

// 파일이면 그 파일을, 폴더면 하위 폴더까지 뒤져 영상과 자막을 모은다.
// 순환할 수 있는 링크(심볼릭 링크, 정션) 폴더로는 들어가지 않는다.
std::vector<fs::path> collectMedia(const fs::path& p);

// 대소문자를 무시하는 경로 비교용 키
std::wstring pathKey(const fs::path& p);
// 탐색기처럼 숫자 크기를 고려하는 정렬 ("2화" < "10화")
bool naturalLess(const std::wstring& a, const std::wstring& b);
// 자막 이름 끝의 언어 태그. "Show.01.ko.forced" -> ".ko.forced", 없으면 ""
std::wstring languageSuffix(const std::wstring& stem);
// 파일들을 한 묶음으로 보고 회차를 추출한다. 표기가 모호하면 묶음 안에서 값이 변하는 숫자를 고른다.
std::vector<std::optional<Episode>> parseEpisodes(const std::vector<fs::path>& files);

enum class Status {
    Ready, Same, NoMatch, Ambiguous, Conflict, Exists, Excluded,
    Source,   // 자막 기준: 영상 이름의 기준이 되는 자막
    Mismatch, // 자막 기준: 한 영상에 이름이 서로 다른 자막이 연결됨
};

struct Subtitle {
    fs::path path;
    int video = -1;        // videos 인덱스, -1이면 없음
    bool manual = false;   // 사용자가 직접 지정 -> 자동 매칭이 건드리지 않음
    bool ambiguous = false;
    bool enabled = true;
    int shiftMs = 0;       // 아직 저장하지 않은 싱크 조절값
    fs::path target;       // plan()이 채움
    Status status = Status::NoMatch;
};

struct Options {
    bool keepLanguage = true;
    bool toVideoFolder = false;
    bool copy = false;
    std::wstring addLanguage; // ".ko"처럼 새 이름 뒤에 붙일 태그. 유지한 태그에 언어가 이미 있으면 붙이지 않는다.
};

void autoMatch(const std::vector<fs::path>& videos, std::vector<Subtitle>& subs);
// 아직 짝이 없는 자막을, 짝이 없는 영상에 정렬 순서대로 배정한다. 배정한 개수를 반환.
int matchInOrder(const std::vector<fs::path>& videos, std::vector<Subtitle>& subs);
void plan(const std::vector<fs::path>& videos, std::vector<Subtitle>& subs, const Options& opt);

struct VideoPlan {
    fs::path target;
    Status status = Status::NoMatch;
};
// 자막 기준: 영상을 짝지어진 자막 이름(언어 태그 제외)으로 바꾸는 계획. 체크된 자막만 기준이 된다.
std::vector<VideoPlan> planVideos(const std::vector<fs::path>& videos, std::vector<Subtitle>& subs);

struct Op {
    fs::path from, to;
    bool copy = false;
    bool ok = false;
    std::wstring error;
    int shiftMs = 0; // 복사할 때만 쓰인다. 복사본의 싱크를 이만큼 옮긴다.
    // execute()가 채운다. 되돌릴 때 실행 직후와 같은 파일인지 확인하는 데 쓴다.
    bool stamped = false;
    uint64_t hash = 0;        // 복사본 내용의 요약값
    size_t size = 0;          // 복사본의 크기
    unsigned long volume = 0; // 이름을 바꾼 파일이 있는 볼륨
    uint64_t fileId = 0;      // 이름을 바꾼 파일의 파일 번호
};
// 기존 파일을 절대 덮어쓰지 않는다. 서로 이름을 맞바꾸는 경우도 처리한다.
void execute(std::vector<Op>& ops);
// 성공했던 작업을 되돌린다. 이름 변경은 복구하고, 복사본은 원본과 같을 때만 지운다.
std::vector<Op> undo(const std::vector<Op>& done);
// undo() 결과에서 실패한 것만 골라, 다시 undo()에 넘길 수 있는 원래 작업으로 돌려준다.
std::vector<Op> undoRemaining(const std::vector<Op>& done, const std::vector<Op>& results);

} // namespace core
