#pragma once
// The analysis worker (editor-tooling-r3.md D212): one thread on the frontend stack runs every
// analysis. The main thread owns documents and output, hands the worker an immutable job and
// gets an immutable Analysis back; nothing else is shared between the two.
#include "workspace.hpp"

namespace crux::lsp {
// Everything one analysis reads, copied or shared immutably at submission.
struct AnalysisJob {
    uint64_t ticket = 0;
    fs::path path;
    std::shared_ptr<const std::string> text;
    int64_t version = 0;
    std::shared_ptr<Overlays> overlays = std::make_shared<Overlays>(); // not copyable itself
    const TargetDescription* target = nullptr;
    bool test_build = true;
    bool probing = false;
    std::optional<size_t> focus; // a probe's cursor byte offset (D270)
    bool trust_disk = false;     // the base's disk view is current (D272)
    // The document's latest earlier analysis (an older version) for a root recheck (D241):
    // from submission on, only the worker touches its program.
    std::shared_ptr<Analysis> base;
    // Set by the main thread to stop the job at its next declaration boundary.
    std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
    // Set: a workspace index build (R3c.3) instead of a document analysis; the fields above
    // but `ticket` and `cancel` are unused then.
    std::shared_ptr<const WorkspaceJob> workspace;
};
struct AnalysisDone {
    uint64_t ticket = 0;
    std::shared_ptr<Analysis> analysis;        // null when cancelled or failed
    std::shared_ptr<WorkspaceIndex> workspace; // a finished workspace build
    bool cancelled = false;
    std::string error; // an exception escaped the analysis
};
class AnalysisWorker {
  public:
    // `finished` runs on the worker thread after each job's result is ready for take().
    explicit AnalysisWorker(std::function<void()> finished);
    ~AnalysisWorker(); // cancels the running job and joins the thread
    AnalysisWorker(const AnalysisWorker&) = delete;
    AnalysisWorker& operator=(const AnalysisWorker&) = delete;
    // One job at a time: submit only after the previous job's result was taken.
    void submit(AnalysisJob job);
    std::optional<AnalysisDone> take();

  private:
    void loop();
    std::function<void()> finished;
    std::mutex mutex;
    std::condition_variable wake;
    std::optional<AnalysisJob> queued;
    std::optional<AnalysisDone> done;
    std::shared_ptr<std::atomic<bool>> running; // cancel flag of the job in progress
    bool stopping = false;
    std::thread thread;
};
} // namespace crux::lsp
