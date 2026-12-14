#pragma once

#include <thread>
#include <atomic>
#include <memory>
#include <vector>
#include "render_queue.h"
#include "d3d12_backend.h"

namespace mcla::native {

class RenderThread {
public:
    RenderThread();
    ~RenderThread();

    void start();
    void stop();

    bool isRunning() const { return running_; }
    bool isD3D12Initialized() const { return d3d12Initialized_; }

    D3D12Backend* GetBackend() { return &backend_; }

    void SetWindowParams(void* hwnd, uint32_t width, uint32_t height);

private:
    struct DrawStage1Meta;
    struct BurstScratch;

    void threadMain();
    void processCommand(const RenderCommand& cmd);
    void LogPipeRow(const DrawCapturedCommand& dc,
                    const D3D12Backend::PreparedDraw& prep,
                    const DrawStage1Meta& meta,
                    const char* pipeStop);
    void PrepareDrawStage1(const RenderCommand& cmd,
                           D3D12Backend::PreparedDraw& prep,
                           DrawStage1Meta& meta);
    void FinalizeDrawAccounting(const RenderCommand& cmd,
                                const D3D12Backend::PreparedDraw& prep,
                                const DrawStage1Meta& meta,
                                bool beganFrame,
                                bool drew,
                                bool cpIssuedDrawCall);
    void ExecuteDrawBurst(const std::vector<RenderCommand>& burst);
    void RecordPreparedDraw(const RenderCommand& cmd,
                            D3D12Backend::PreparedDraw& prep,
                            DrawStage1Meta& meta);
    bool AdmitCommand(const RenderCommand& cmd);
    struct TwoStageRing;
    void RunTwoStage();
    void PrepThreadMain();

    std::thread thread_;
    std::thread heartbeat_;
    std::atomic<bool> running_;
    std::atomic<bool> shouldStop_;
    std::atomic<bool> d3d12Initialized_{false};
    D3D12Backend backend_;
    std::unique_ptr<BurstScratch> burstScratch_;
    std::unique_ptr<TwoStageRing> ring2_;
    std::thread prepThread_;

    void* pendingHwnd_{nullptr};
    uint32_t pendingWidth_{0};
    uint32_t pendingHeight_{0};
};

extern RenderThread g_renderThread;

uint32_t MapXenosColorFormatToDxgi(uint32_t colorFormat);

}
