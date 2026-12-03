#pragma once

#include "storage/page_range.h"

namespace riag {
namespace storage {

class FileHandle;

class PageAllocator {
public:
    explicit PageAllocator(FileHandle* fileHandle) : dataFH(fileHandle) {}
    virtual ~PageAllocator() = default;

    virtual PageRange allocatePageRange(common::page_idx_t numPages) = 0;
    common::page_idx_t allocatePage() { return allocatePageRange(1).startPageIdx; }

    // Only used during checkpoint
    virtual void freePageRange(PageRange block) = 0;
    void freePage(common::page_idx_t pageIdx) { freePageRange(PageRange(pageIdx, 1)); }

    // Pages a checkpoint no longer refers to while an open reader still reads them (see
    // PageReclaimDeferral). An allocator that writes checkpoint images lists them as free in
    // every image until releaseHeldPageRange, and reuses them only after it. By default the
    // hold does nothing and the release is a plain free.
    virtual void holdFreedPageRange(PageRange) {}
    virtual void releaseHeldPageRange(PageRange block) { freePageRange(block); }

    // Takes back a free of `block` that the running checkpoint made, when a failure hands the
    // range back to the owner that freed it. Returns whether there was such a free.
    virtual bool revokeFreedPageRange(PageRange block) = 0;

    FileHandle* getDataFH() const { return dataFH; }

private:
    FileHandle* dataFH;
};
} // namespace storage
} // namespace riag
