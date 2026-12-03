#pragma once

#include <memory>
#include <vector>

#include "storage/page_range.h"

namespace riag::storage {
class PageAllocator;
struct SegmentState;

// Pages a CSR scan already started reading. A checkpoint that rewrites those
// pages queues the free here instead of releasing them, and skips in-place
// updates that would overwrite the same pages. The free runs when the last
// scan drops the pin.
class PageReclaimDeferral {
public:
    static std::shared_ptr<PageReclaimDeferral> create();

    void defer(PageRange range, PageAllocator& pageAllocator);
    void defer(const SegmentState& state, PageAllocator& pageAllocator);
    // Drop queued frees without releasing the pages. Used when a checkpoint
    // throws and the old pages are still the live ones.
    void discard();
    // The checkpoint that queued these frees succeeded. `next` is the deferral of the group
    // it wrote, which can still share pages with the one the scans pinned (unchanged columns
    // are not rewritten). Holding it keeps later checkpoints deferring those pages for as
    // long as a scan holds this one. The image that checkpoint writes no longer refers to the
    // queued pages, so from here on they are held free in every image (see
    // PageAllocator::holdFreedPageRange) until the destructor releases them.
    void commit(std::shared_ptr<PageReclaimDeferral> next);

    ~PageReclaimDeferral();

    static PageReclaimDeferral*& current();

private:
    struct Free {
        PageRange range;
        PageAllocator* pageAllocator;
    };

    std::vector<Free> frees;
    bool committed = false;
    std::shared_ptr<PageReclaimDeferral> successor;
};

class PageReclaimDeferralScope {
public:
    explicit PageReclaimDeferralScope(PageReclaimDeferral* deferral)
        : previous{PageReclaimDeferral::current()} {
        PageReclaimDeferral::current() = deferral;
    }
    ~PageReclaimDeferralScope() { PageReclaimDeferral::current() = previous; }

    PageReclaimDeferralScope(const PageReclaimDeferralScope&) = delete;
    PageReclaimDeferralScope& operator=(const PageReclaimDeferralScope&) = delete;

private:
    PageReclaimDeferral* previous;
};

} // namespace riag::storage
