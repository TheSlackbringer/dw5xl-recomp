#pragma once

#include "runtime/gs/gs_types.h"

#include <cstdint>
#include <vector>

namespace ps2x { class StateArchive; }

class GSRasterBackend
{
public:
    virtual ~GSRasterBackend() = default;

    virtual void Initialize(uint8_t *vram, uint32_t vramSize) = 0;
    virtual void Reset() = 0;

    virtual void Submit(const GSPrimitiveBatch &batch) = 0;
    virtual void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) = 0;

    virtual void BeginTransfer(const GSTransferCommand &command) = 0;
    virtual void UploadImage(const uint8_t *data, uint32_t sizeBytes) = 0;

    virtual void Flush() = 0;
    virtual void TextureFlush() = 0;
    virtual void Sync(GSSyncReason reason) = 0;
    virtual PresentationFrame Present(const GSPresentationRequest &request) = 0;
    virtual bool PresentInto(const GSPresentationRequest &request, PresentationFrame &out)
    {
        out = Present(request);
        return true;
    }

    // Issue 023: end-of-field scanout. SubmitFieldScanout runs on the GS side in order with the game's GS work, at the
    // end of field request.vsyncTick, and starts reading that field; CollectFieldScanouts (window thread) turns the
    // finished reads into `out`, first waiting for the read of field `waitForField` if it is not UINT64_MAX; reads of
    // fields after `maxField` stay for a later call (issue 023 fix 2: a frame shows exactly the field it was given).
    // Renderers without it return false and the window reads at host time (Present/PresentInto).
    virtual bool SubmitFieldScanout(const GSPresentationRequest &request)
    {
        (void)request;
        return false;
    }
    virtual bool CollectFieldScanouts(PresentationFrame &out, uint64_t waitForField, uint64_t maxField = UINT64_MAX)
    {
        (void)out;
        (void)waitForField;
        (void)maxField;
        return false;
    }

    virtual bool ClearFramebuffer(const GSContext &context, uint32_t rgba) = 0;
    virtual uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) = 0;

    virtual uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const = 0;
    virtual void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) = 0;
    virtual void SnapshotVram(std::vector<uint8_t> &out) const = 0;
    virtual GSTransferSnapshot GetTransferSnapshot() const = 0;

    // DW5XL (issue 027): renderer state for save states (VRAM the renderer owns, register shadows, transfers).
    // Called on the EE executor at a quiet point after a flush. Renderers without support refuse.
    virtual void SerializeState(ps2x::StateArchive &archive);

    virtual void SetResolutionScale(uint32_t scale) { (void)scale; }
    virtual uint32_t GetResolutionScale() const { return 1; }
    // Anti-aliasing samples per output pixel, independent of the output scale.
    virtual void SetAASamples(uint32_t samples) { (void)samples; }
    virtual uint32_t GetAASamples() const { return 1; }
    virtual uint32_t GetMaxSamples() const { return 16; }   // the GPU's limit for scale and anti-aliasing together
    void setResolutionScale(uint32_t scale) { SetResolutionScale(scale); }
    uint32_t getResolutionScale() const { return GetResolutionScale(); }
};
