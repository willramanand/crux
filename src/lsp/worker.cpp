// The analysis worker thread (D212).
#include "worker.hpp"

#include "stack.hpp"
#include "transport.hpp"

namespace crux::lsp {
AnalysisWorker::AnalysisWorker(std::function<void()> done_hook) : finished(std::move(done_hook)) {
    // The frontend recurses per nesting level, so analyses need the frontend stack. When that
    // thread cannot start, the loop runs on this plain thread under its smaller budget (the
    // depth guards shrink, as for run_on_frontend_stack).
    thread = std::thread([this] {
        try {
            if (run_on_frontend_threads(1, [this](size_t) { loop(); }) == 0) {
                loop();
            }
        } catch (const std::exception& error) {
            std::fprintf(stderr, "crux lsp: analysis worker stopped: %s\n", error.what());
        }
    });
}
AnalysisWorker::~AnalysisWorker() {
    {
        std::lock_guard lock(mutex);
        stopping = true;
        if (running) {
            running->store(true);
        }
    }
    wake.notify_all();
    thread.join();
}
void AnalysisWorker::submit(AnalysisJob job) {
    {
        std::lock_guard lock(mutex);
        queued = std::move(job);
    }
    wake.notify_all();
}
std::optional<AnalysisDone> AnalysisWorker::take() {
    std::lock_guard lock(mutex);
    return std::exchange(done, std::nullopt);
}
void AnalysisWorker::loop() {
    for (;;) {
        std::optional<AnalysisJob> job;
        {
            std::unique_lock lock(mutex);
            wake.wait(lock, [&] { return stopping || queued.has_value(); });
            if (stopping) {
                return;
            }
            job = std::exchange(queued, std::nullopt);
            running = job->cancel;
        }
        AnalysisDone result;
        result.ticket = job->ticket;
        try {
            const CancellationScope cancellation(job->cancel.get());
            if (job->workspace) {
                result.workspace = build_workspace(*job->workspace);
            } else {
                result.analysis =
                    analyze(job->path, *job->text, job->version, *job->overlays, *job->target,
                            job->probing, job->base, job->focus, job->trust_disk, job->test_build);
            }
        } catch (const AnalysisCancelled&) {
            result.cancelled = true;
        } catch (const std::exception& error) {
            result.error = error.what();
            if (transport_hooks.internal_error) {
                transport_hooks.internal_error(result.error);
            }
        } catch (...) {
            result.error = "unknown exception";
        }
        job.reset(); // the snapshots die here, not on the main thread's watch
        {
            std::lock_guard lock(mutex);
            running.reset();
            done = std::move(result);
        }
        finished();
    }
}
} // namespace crux::lsp
