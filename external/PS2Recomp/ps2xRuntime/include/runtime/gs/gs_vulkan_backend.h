// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "runtime/gs/gs_backend.h"
#include <memory>

// GS rasterization and texture/VRAM operations execute in paraLLEl-GS Vulkan
// compute shaders. The native EE/IOP runtime and frontend remain in place.
class GSVulkanBackend final : public GSRasterBackend
{
public:
    GSVulkanBackend();
    ~GSVulkanBackend() override;
    void Initialize(uint8_t *, uint32_t) override;
    void Reset() override;
    void SerializeState(ps2x::StateArchive &archive) override; // DW5XL (issue 027)
    void Submit(const GSPrimitiveBatch &) override;
    void SubmitPacked(const GSDrawState &, uint64_t uv, const uint8_t *data, uint32_t vertices, uint32_t draws);
    void LoadClut(const GSTex0Reg &, const GSTexClutReg &) override;
    void BeginTransfer(const GSTransferCommand &) override;
    void UploadImage(const uint8_t *, uint32_t) override;
    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason) override;
    PresentationFrame Present(const GSPresentationRequest &) override;
    bool PresentInto(const GSPresentationRequest &, PresentationFrame &) override;
    bool SubmitFieldScanout(const GSPresentationRequest &) override;
    bool CollectFieldScanouts(PresentationFrame &, uint64_t, uint64_t) override;
    bool ClearFramebuffer(const GSContext &, uint32_t) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *, uint32_t) override;
    uint32_t ReadVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const override;
    void WriteVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override;
    void SnapshotVram(std::vector<uint8_t> &) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;
    void SetResolutionScale(uint32_t scale) override;
    uint32_t GetResolutionScale() const override;
    void SetAASamples(uint32_t samples) override;
    uint32_t GetAASamples() const override;
    uint32_t GetMaxSamples() const override;
private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
