#pragma once
#include "common.hpp"
#include <functional>

struct VaultFolder {
    std::wstring path;
    std::wstring label;
    bool enabled = true;
    int fileCount = 0;
};

struct VaultDoc {
    std::wstring path;
    std::wstring name;
    std::wstring folderLabel;
    std::wstring courseTag;
    std::wstring ext;
    std::wstring text;
    std::vector<std::wstring> topTerms;
    bool lit = false; // Lit on Constellation when retrieved by a query
};

struct CourseDeadline {
    std::wstring id;
    std::wstring dateIso; // YYYY-MM-DD
    std::wstring course;
    std::wstring title;
    std::wstring weight;
    bool done = false;
    bool isCrunch = false;
};

struct ConstellationNode {
    std::wstring id;
    std::wstring label;
    int kind = 0; // 0=Course, 1=File/Source, 2=Deadline/Task
    float x = 0.5f; // normalized 0..1 inside map box
    float y = 0.5f;
    bool lit = false;
    int parentIdx = -1;
};

struct SavedRoutine {
    std::wstring id;
    std::wstring name;
    std::vector<std::wstring> steps;
    std::wstring createdDate;
};

struct FadingGuide {
    std::wstring id;
    std::wstring title;
    std::wstring targetHint;
    std::vector<std::wstring> steps;
    int completions = 0; // 0=Lasso+Bubble, 1=Ring+Hint, >=2=Faded
    double lastSec = 0.0;
    double bestSec = 0.0;
};

struct PageWatch {
    std::wstring id;
    std::wstring url;
    std::wstring label;
    uint64_t lastHash = 0;
    std::wstring lastSnippet;
    std::wstring lastDiffPreview;
    bool changed = false;
    int checkIntervalMin = 10;
    int64_t lastCheckEpoch = 0;
};

struct DiaryEntry {
    std::wstring timeStr;
    std::wstring prompt;
    std::wstring summary;
};

struct MorningConfig {
    bool enabled = true;
    int mode = 0; // 0=Auto on first wakeup (5s opt-out), 1=Ask first, 2=Manual only
    std::wstring lastRunDate; // YYYY-MM-DD
    std::vector<std::wstring> steps;
};

class KnowledgeVault {
public:
    KnowledgeVault();

    void Load();
    void Save();

    // Folders & Local Index (max 200 files/folder, 2 MB/file)
    bool AddFolder(const std::wstring& folderPath);
    void ToggleFolder(size_t idx);
    void RemoveFolder(size_t idx);
    void ReindexFolders();
    std::vector<VaultFolder> GetFolders() const;
    std::vector<VaultDoc> GetDocs() const;
    std::vector<VaultDoc> QueryRelevant(const std::wstring& query, size_t maxResults = 4);
    std::vector<ConstellationNode> GetConstellation() const;

    // Document extraction & Syllabus ingestion
    static std::wstring ExtractTextFromFile(const std::wstring& filePath);
    int IngestFile(const std::wstring& filePath, const std::wstring& aiExtractedLines = {});
    std::vector<CourseDeadline> GetDeadlines() const;
    void ToggleDeadlineDone(size_t idx);
    void ClearLitNodes();

    // Routines
    std::vector<SavedRoutine> GetRoutines() const;
    void AddRoutine(const std::wstring& name, const std::vector<std::wstring>& steps);
    void RemoveRoutine(size_t idx);

    // Fading Guides
    std::vector<FadingGuide> GetGuides() const;
    void AddOrUpdateGuide(const std::wstring& title, const std::wstring& targetHint, const std::vector<std::wstring>& steps);
    void RecordGuideCompletion(size_t idx, double elapsedSec);
    void RemoveGuide(size_t idx);

    // Web Page Watches (untrusted content until user explicitly opens/summarizes)
    std::vector<PageWatch> GetWatches() const;
    void AddWatch(const std::wstring& url, const std::wstring& label);
    void RemoveWatch(size_t idx);
    void ClearWatchFlag(size_t idx);
    bool PollDueWatches(std::vector<std::wstring>& outChangedLabels); // returns true if any changed

    // Morning Routine
    MorningConfig GetMorningConfig() const;
    void SetMorningEnabled(bool on);
    void CycleMorningMode();
    void SetMorningSteps(const std::vector<std::wstring>& steps);
    bool ShouldOfferMorningToday() const;
    void MarkMorningRanToday();

    // Local Diary ("where did I leave off")
    void AppendDiary(const std::wstring& prompt, const std::wstring& summary);
    std::vector<DiaryEntry> GetRecentDiary(size_t maxItems = 12) const;

    std::wstring BuildPromptContext(const std::wstring& query);
    std::wstring GetVaultDir() const { return vaultDir_; }

private:
    void RebuildConstellationLocked();
    void ComputeCrunchWeeksLocked();
    static uint64_t HashTextFnv1a(const std::wstring& s);
    static std::wstring TodayIso();
    static std::wstring NowTimeShort();

    std::wstring vaultDir_;
    mutable std::mutex mu_;
    std::vector<VaultFolder> folders_;
    std::vector<VaultDoc> docs_;
    std::vector<CourseDeadline> deadlines_;
    std::vector<ConstellationNode> nodes_;
    std::vector<SavedRoutine> routines_;
    std::vector<FadingGuide> guides_;
    std::vector<PageWatch> watches_;
    std::vector<DiaryEntry> diary_;
    MorningConfig morning_;
};
