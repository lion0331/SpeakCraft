#include "book_json.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <new>
#include <sstream>
#include <utility>

#include "json.hpp"

namespace {

// 将带 UTF-16 BOM 的字节解码为 UTF-8；校验奇数字节、孤立代理项和转换失败。
// error 非空表示解码失败；只有纯 BOM（内容为空）时返回空串且 error 为空。
bool DecodeUtf16Bom(const std::string& bytes, bool bigEndian, std::string& outUtf8, std::wstring& error) {
    outUtf8.clear();
    error.clear();
    const wchar_t* label = bigEndian ? L"UTF-16BE" : L"UTF-16LE";
    if (bytes.size() < 2) { error = std::wstring(label) + L" 文件损坏"; return false; }
    if (((bytes.size() - 2) % 2) != 0) {
        error = std::wstring(label) + L" 文件损坏（BOM 后存在奇数孤立字节）";
        return false;
    }
    const size_t n = (bytes.size() - 2) / 2;
    std::wstring wide(n, L'\0');
    for (size_t i = 0; i < n; ++i) {
        const unsigned char b0 = static_cast<unsigned char>(bytes[2 + i * 2]);
        const unsigned char b1 = static_cast<unsigned char>(bytes[2 + i * 2 + 1]);
        const uint16_t unit = bigEndian
            ? static_cast<uint16_t>((b0 << 8) | b1)
            : static_cast<uint16_t>((b1 << 8) | b0);
        wide[i] = static_cast<wchar_t>(unit);
    }
    for (size_t i = 0; i < n; ++i) {
        const uint16_t unit = static_cast<uint16_t>(wide[i]);
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            if (i + 1 >= n) {
                error = std::wstring(label) + L" 文件损坏（存在孤立的高位代理项）";
                return false;
            }
            const uint16_t low = static_cast<uint16_t>(wide[i + 1]);
            if (low < 0xDC00 || low > 0xDFFF) {
                error = std::wstring(label) + L" 文件损坏（存在孤立的高位代理项）";
                return false;
            }
            ++i;
        } else if (unit >= 0xDC00 && unit <= 0xDFFF) {
            error = std::wstring(label) + L" 文件损坏（存在孤立的低位代理项）";
            return false;
        }
    }
    outUtf8 = nlohmann::wide_to_utf8(wide);
    if (!wide.empty() && outUtf8.empty()) {
        error = std::wstring(label) + L" 转换为 UTF-8 失败";
        return false;
    }
    return true;
}

// 读取文本文件并自动去除 UTF-8 BOM；若为 UTF-16(LE/BE) 自动转换为 UTF-8。
// error 非空表示读取/解码失败；空文件返回空串且 error 为空，由调用方按“文件为空”提示。
std::string ReadAllText(const std::wstring& path, std::wstring& error) {
    error.clear();
    constexpr std::streamoff kMaxBookFileBytes = 64LL * 1024 * 1024;
    std::ifstream file(path, std::ios::binary);
    if (!file) { error = L"无法打开文件"; return ""; }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size < 0) { error = L"无法读取文件大小"; return ""; }
    if (size > kMaxBookFileBytes) { error = L"文件超过 64MB 上限"; return ""; }
    file.seekg(0, std::ios::beg);
    std::string bytes(static_cast<size_t>(size), '\0');
    if (size > 0 && !file.read(bytes.data(), static_cast<std::streamsize>(size))) {
        error = L"读取文件内容失败";
        return "";
    }
    if (bytes.size() < 2) return bytes;

    // UTF-8 BOM: EF BB BF
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB &&
        static_cast<unsigned char>(bytes[2]) == 0xBF) {
        bytes.erase(0, 3);
        return bytes;
    }

    // UTF-16 LE BOM: FF FE
    if (static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE) {
        std::string utf8;
        if (!DecodeUtf16Bom(bytes, false, utf8, error)) return "";
        return utf8;
    }

    // UTF-16 BE BOM: FE FF
    if (static_cast<unsigned char>(bytes[0]) == 0xFE && static_cast<unsigned char>(bytes[1]) == 0xFF) {
        std::string utf8;
        if (!DecodeUtf16Bom(bytes, true, utf8, error)) return "";
        return utf8;
    }

    return bytes;
}

// 兼容两种格式：
//   [ { "book": 1, "lesson": 1, "sentences": [...] }, ... ]
//   { "lessons": [ { ... }, ... ] }
bool ParseLessonFile(const std::string& text, std::vector<Lesson>& out) {
    nlohmann::json root = nlohmann::json::parse(text);

    const nlohmann::json* arr = nullptr;
    if (root.is_array()) {
        arr = &root;
    } else if (root.is_object() && root.contains("lessons") && root["lessons"].is_array()) {
        arr = &root["lessons"];
    }
    if (!arr) return false;

    for (size_t i = 0; i < arr->size(); ++i) {
        const nlohmann::json& item = (*arr)[i];
        if (!item.is_object()) continue;
        if (!item.contains("sentences") || !item["sentences"].is_array()) continue;

        Lesson lesson;
        lesson.book = item.value<int>("book", 0);
        lesson.lesson = item.value<int>("lesson", 0);
        const nlohmann::json& sents = item["sentences"];
        for (size_t k = 0; k < sents.size(); ++k) {
            const nlohmann::json& s = sents[k];
            if (s.is_string()) {
                std::wstring sentence = nlohmann::utf8_to_wide(s.get<std::string>());
                // 跳过空句或纯空白句，去掉首尾空白，避免导航停在空条目或朗读时带多余空白。
                const size_t b = sentence.find_first_not_of(L" \t\r\n");
                if (b != std::wstring::npos) {
                    const size_t e = sentence.find_last_not_of(L" \t\r\n");
                    sentence = sentence.substr(b, e - b + 1);
                    lesson.sentences.push_back(std::move(sentence));
                }
            }
        }
        if (lesson.book > 0 && lesson.lesson > 0 && !lesson.sentences.empty()) {
            out.push_back(std::move(lesson));
        }
    }
    return true;
}

} // namespace

bool BookManager::LoadFromDirectory(const std::wstring& dir) {
    m_lessons.clear();
    m_loadWarnings.clear();
    auto baseName = [](const std::wstring& p) -> std::wstring {
        const size_t pos = p.find_last_of(L"\\/");
        return pos == std::wstring::npos ? p : p.substr(pos + 1);
    };
    auto addWarning = [this](const std::wstring& name, const std::wstring& reason) {
        try {
            m_loadWarnings.push_back(name + L"：" + reason);
        } catch (...) {}
    };
    try {
        std::wstring pattern = dir;
        if (!pattern.empty() && pattern.back() != L'\\') pattern += L'\\';
        pattern += L"*.json";

        WIN32_FIND_DATAW fd = {};
        HANDLE hFind = ::FindFirstFileW(pattern.c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE) return false;
        struct FindHandleGuard {
            HANDLE handle = INVALID_HANDLE_VALUE;
            ~FindHandleGuard() {
                if (handle != INVALID_HANDLE_VALUE) ::FindClose(handle);
            }
        } findGuard{ hFind };

        std::vector<std::wstring> files;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                std::wstring path = dir;
                if (!path.empty() && path.back() != L'\\') path += L'\\';
                path += fd.cFileName;
                files.push_back(path);
            }
        } while (::FindNextFileW(hFind, &fd));

        // 按文件名排序，保证多个文件出现重复 book/lesson 时保留哪一份是确定的。
        std::sort(files.begin(), files.end());
        for (const auto& file : files) {
            const size_t oldSize = m_lessons.size();
            const std::wstring name = baseName(file);
            try {
                std::wstring readError;
                std::string text = ReadAllText(file, readError);
                if (!readError.empty()) {
                    addWarning(name, readError);
                    continue;
                }
                if (text.empty()) {
                    addWarning(name, L"文件为空");
                    continue;
                }
                // 先解析到临时数组，整份文件成功后一次性合并，避免异常时把半份教材留在内存里。
                std::vector<Lesson> parsed;
                if (!ParseLessonFile(text, parsed)) {
                    addWarning(name, L"缺少 lessons 数组或教材结构不受支持");
                    continue;
                }
                if (parsed.empty()) {
                    addWarning(name, L"未包含有效课程（需要 book/lesson 和至少一个非空句子）");
                    continue;
                }
                for (auto& lesson : parsed) m_lessons.push_back(std::move(lesson));
            } catch (const std::bad_alloc&) {
                try { m_lessons.resize(oldSize); } catch (...) {}
                addWarning(name, L"内存不足，已跳过");
                continue;
            } catch (const std::exception&) {
                // 读取/分配/JSON 解析异常不能穿透到 UI 初始化；回滚本文件已追加的部分后继续加载其他文件。
                try { m_lessons.resize(oldSize); } catch (...) {}
                addWarning(name, L"JSON 解析失败或文件内容损坏");
                continue;
            } catch (...) {
                try { m_lessons.resize(oldSize); } catch (...) {}
                addWarning(name, L"加载失败");
                continue;
            }
        }

        // 用稳定排序保留前面文件名排序决定的文件先后顺序，保证重复 book/lesson 时保留的那一份是确定的。
        auto lessonLess = [](const Lesson& a, const Lesson& b) {
            if (a.book != b.book) return a.book < b.book;
            return a.lesson < b.lesson;
        };
        auto dedupLessons = [this]() {
            m_lessons.erase(std::unique(m_lessons.begin(), m_lessons.end(),
                [](const Lesson& a, const Lesson& b) {
                    return a.book == b.book && a.lesson == b.lesson;
                }), m_lessons.end());
        };
        // 原地稳定插入排序：不申请额外内存，且能保持文件顺序决定的重复课程取舍。
        auto stableInsertionSortLessons = [&]() {
            for (size_t i = 1; i < m_lessons.size(); ++i) {
                Lesson moving = std::move(m_lessons[i]);
                size_t j = i;
                while (j > 0 && lessonLess(moving, m_lessons[j - 1])) {
                    m_lessons[j] = std::move(m_lessons[j - 1]);
                    --j;
                }
                m_lessons[j] = std::move(moving);
            }
        };
        try {
            std::stable_sort(m_lessons.begin(), m_lessons.end(), lessonLess);
            dedupLessons();
        } catch (...) {
            // stable_sort 需要额外缓冲，内存不足时不能把前面已成功加载的全部教材清空。
            // 退回到不额外分配内存的原地稳定排序，并保留去重结果；即使备用排序也失败，也保留现有课程。
            try {
                stableInsertionSortLessons();
                dedupLessons();
                addWarning(L"教材排序", L"稳定排序内存不足，已使用备用排序");
            } catch (...) {
                addWarning(L"教材排序", L"排序失败，已保留未排序课程");
            }
        }
    } catch (...) {
        // 枚举/分配/排序任一阶段异常都不能逃出启动路径；排序阶段已单独兜底，这里只处理更早的异常。
        try { m_lessons.clear(); } catch (...) {}
        return false;
    }
    return !m_lessons.empty();
}

void BookManager::AppendLoadWarnings(const std::vector<std::wstring>& extra) {
    for (const auto& w : extra) {
        try {
            m_loadWarnings.push_back(w);
        } catch (...) {
            break;
        }
    }
}

std::vector<int> BookManager::BookNumbers() const {
    std::vector<int> nums;
    nums.reserve(16);
    for (const auto& l : m_lessons) nums.push_back(l.book);
    std::sort(nums.begin(), nums.end());
    nums.erase(std::unique(nums.begin(), nums.end()), nums.end());
    return nums;
}

std::vector<int> BookManager::LessonNumbersForBook(int book) const {
    std::vector<int> nums;
    for (const auto& l : m_lessons) {
        if (l.book == book) nums.push_back(l.lesson);
    }
    std::sort(nums.begin(), nums.end());
    nums.erase(std::unique(nums.begin(), nums.end()), nums.end());
    return nums;
}

const Lesson* BookManager::FindLesson(int book, int lesson) const {
    for (const auto& l : m_lessons) {
        if (l.book == book && l.lesson == lesson) return &l;
    }
    return nullptr;
}

bool BookManager::GetSentence(int book, int lesson, size_t index, std::wstring& out) const {
    const Lesson* p = FindLesson(book, lesson);
    if (!p || index >= p->sentences.size()) return false;
    out = p->sentences[index];
    return true;
}

size_t BookManager::SentenceCount(int book, int lesson) const {
    const Lesson* p = FindLesson(book, lesson);
    return p ? p->sentences.size() : 0;
}
