#include "storage/optimistic_allocator.h"

#include "storage/page_manager.h"

namespace riag::storage {
OptimisticAllocator::OptimisticAllocator(PageManager& pageManager)
    : PageAllocator(pageManager.getDataFH()), pageManager(pageManager) {}

PageRange OptimisticAllocator::allocatePageRange(common::page_idx_t numPages) {
    auto pageRange = pageManager.allocatePageRange(numPages);
    if (numPages > 0) {
        std::unique_lock lck{mtx};
        optimisticallyAllocatedPages.push_back(pageRange);
    }
    return pageRange;
}

void OptimisticAllocator::freePageRange(PageRange block) {
    pageManager.freePageRange(block);
}

bool OptimisticAllocator::revokeFreedPageRange(PageRange block) {
    return pageManager.revokeFreedPageRange(block);
}

void OptimisticAllocator::rollback() {
    std::unique_lock lck{mtx};
    for (const auto& entry : optimisticallyAllocatedPages) {
        pageManager.freeImmediatelyRewritablePageRange(pageManager.getDataFH(), entry);
    }
    optimisticallyAllocatedPages.clear();
}

void OptimisticAllocator::commit() {
    std::unique_lock lck{mtx};
    optimisticallyAllocatedPages.clear();
}
} // namespace riag::storage
