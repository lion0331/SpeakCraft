#include "book_json.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <fstream>
#include <new>
#include <sstream>
#include <utility>

#include "json.hpp"

namespace {

// 读取文本文件并自动去除 UTF-8 BOM；若为 UTF-16(LE/BE) 自动转换为 UTF-8。
// error 非空表示读取/解码失败；空文件返回空串且 error 为空，由调用方按“文件为空”提示。
std::string ReadAllText(const std::wstring& path, std::wstring& error) {
    error.clear();
    constexpr std::streamoff kMaxBookFileBytes = 8 * 1024 * 1024;
    std::ifstream file(path, std::ios::binary);
    if (!file) { error = L"无法打开文件"; return ""; }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size < 0) { error = L"无法读取文件大小"; return ""; }
    if (size > kMaxBookFileBytes) { error = L"文件超过 8MB 上限"; return ""; }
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
        if (((bytes.size() - 2) % 2) != 0) { error = L"UTF-16LE 文件损坏（BOM 后存在奇数孤立字节）"; return ""; }
        std::wstring wide;
        size_t n = (bytes.size() - 2) / 2;
        wide.resize(n);
        if (n > 0) std::memcpy(wide.data(), bytes.data() + 2, n * 2);
        return nlohmann::wide_to_utf8(wide);
    }

    // UTF-16 BE BOM: FE FF
    if (static_cast<unsigned char>(bytes[0]) == 0xFE && static_cast<unsigned char>(bytes[1]) == 0xFF) {
        if (((bytes.size() - 2) % 2) != 0) { error = L"UTF-16BE 文件损坏（BOM 后存在奇数孤立字节）"; return ""; }
        std::wstring wide;
        size_t n = (bytes.size() - 2) / 2;
        wide.resize(n);
        for (size_t i = 0; i < n; ++i) {
            unsigned char hi = static_cast<unsigned char>(bytes[2 + i * 2]);
            unsigned char lo = static_cast<unsigned char>(bytes[2 + i * 2 + 1]);
            wide[i] = static_cast<wchar_t>((hi << 8) | lo);
        }
        return nlohmann::wide_to_utf8(wide);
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
                // 跳过空句或纯空白句，避免导航停在无法朗读/评测的空条目上。
                const size_t b = sentence.find_first_not_of(L" \t\r\n");
                if (b != std::wstring::npos) {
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
        std::stable_sort(m_lessons.begin(), m_lessons.end(), [](const Lesson& a, const Lesson& b) {
            if (a.book != b.book) return a.book < b.book;
            return a.lesson < b.lesson;
        });

        // 多个文件里出现相同 book/lesson 时只保留第一份，避免下拉框出现重复课程。
        m_lessons.erase(std::unique(m_lessons.begin(), m_lessons.end(),
            [](const Lesson& a, const Lesson& b) {
                return a.book == b.book && a.lesson == b.lesson;
            }), m_lessons.end());
    } catch (...) {
        // 枚举/分配/排序任一阶段异常都不能逃出启动路径。
        try { m_lessons.clear(); } catch (...) {}
        return false;
    }
    return !m_lessons.empty();
}

std::vector<int> BookManager::BookNumbers() const {
    std::vector<int> nums;
    for (const auto& l : m_lessons) {
        if (nums.empty() || nums.back() != l.book) nums.push_back(l.book);
    }
    return nums;
}

std::vector<int> BookManager::LessonNumbersForBook(int book) const {
    std::vector<int> nums;
    for (const auto& l : m_lessons) {
        if (l.book == book) nums.push_back(l.lesson);
    }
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
