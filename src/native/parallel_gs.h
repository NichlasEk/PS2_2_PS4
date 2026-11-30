#pragma once
#include "runtime/gs/gs_backend.h"
#include <memory>

// The GS frontend retains its register, interrupt and transfer accounting.
// A GIF renderer consumes the original commands before the frontend expands them.
class GradiusGifBackend : public GSRasterBackend {
  public:
    virtual void packet(const uint8_t *, uint32_t) = 0;
    virtual void reg(uint8_t, uint64_t) = 0;
    virtual void image(uint64_t, uint64_t, uint64_t, uint64_t, const uint8_t *, uint32_t) = 0;
};

struct GSRegisters;
std::unique_ptr<GSRasterBackend> createGradiusVulkanBackend(const GSRegisters &);
