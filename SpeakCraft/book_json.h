#pragma once
#include <string>
#include <vector>

// 教材中的一课
struct Lesson {
    int book = 0;
    int lesson = 0;
    std::vector<std::wstring> sentences;
};

// 读取外部 JSON 教材（exe 同级 /books/*.json），绝不打包进 RC
class BookManager {
public:
    bool LoadFromDirectory(const std::wstring& dir);

    const std::vector<Lesson>& Lessons() const { return m_lessons; }
    // 加载过程中被跳过的文件/原因，供界面提示，避免教材损坏时静默缺失。
    const std::vector<std::wstring>& LoadWarnings() const { return m_loadWarnings; }
    // 把先前候选目录尝试加载时产生的警告追加进来（跨目录回退时避免前面目录的损坏提示被清空）。
    void AppendLoadWarnings(const std::vector<std::wstring>& extra);

    std::vector<int> BookNumbers() const;
    std::vector<int> LessonNumbersForBook(int book) const;

    const Lesson* FindLesson(int book, int lesson) const;
    bool GetSentence(int book, int lesson, size_t index, std::wstring& out) const;
    size_t SentenceCount(int book, int lesson) const;

private:
    std::vector<Lesson> m_lessons;
    std::vector<std::wstring> m_loadWarnings;
};
