#include "storage/checkpointer.h"

#include <chrono>
#include <cstdio>
#include <string_view>
#include <thread>
#include <vector>

#include "catalog/catalog.h"
#include "catalog/namespace_catalog.h"
#include "common/constants.h"
#include "common/exception/io.h"
#include "common/exception/runtime.h"
#include "common/file_system/file_info.h"
#include "common/file_system/file_system.h"
#include "common/file_system/virtual_file_system.h"
#include "common/serializer/buffered_file.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/in_mem_file_writer.h"
#include "extension/extension_manager.h"
#include "main/client_context.h"
#include "main/database.h"
#include "main/database_manager.h"
#include "main/db_config.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/database_header.h"
#include "storage/partition_storage_registry.h"
#include "storage/shadow_utils.h"
#include "storage/storage_manager.h"
#include "storage/storage_utils.h"
#include "storage/storage_version_info.h"
#include "storage/wal/local_wal.h"
#include "transaction/transaction.h"
#include <format>

namespace riag {
namespace storage {

namespace {

void writeDatabaseHeaderToStorage(main::ClientContext& clientContext, const DatabaseHeader& header,
    StorageManager& storageManager) {
    auto headerWriter =
        std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
    common::Serializer headerSerializer(headerWriter);
    header.serialize(headerSerializer);
    auto headerPage = headerWriter->getPage(0);

    auto dataFH = storageManager.getDataFH();
    auto& shadowFile = storageManager.getShadowFile();
    auto shadowHeader = ShadowUtils::createShadowVersionIfNecessaryAndPinPage(
        common::StorageConstants::DB_HEADER_PAGE_IDX, true /* skipReadingOriginalPage */, *dataFH,
        shadowFile);
    memcpy(shadowHeader.frame, headerPage.data(), common::RIAG_PAGE_SIZE);
    shadowFile.getShadowingFH().unpinPage(shadowHeader.shadowPage);

    storageManager.setDatabaseHeader(std::make_unique<DatabaseHeader>(header));
}

bool isLockContention(const common::IOException& exception) {
    return std::string(exception.what()).find("Could not set lock") != std::string::npos;
}

std::unique_ptr<common::FileInfo> acquireCheckpointWriteLock(main::ClientContext& clientContext,
    const std::string& lockPath) {
    auto vfs = common::VirtualFileSystem::GetUnsafe(clientContext);
    while (true) {
        try {
            return vfs->openFile(lockPath,
                common::FileOpenFlags(common::FileFlags::READ_ONLY | common::FileFlags::WRITE |
                                          common::FileFlags::CREATE_IF_NOT_EXISTS,
                    common::FileLockType::WRITE_LOCK),
                &clientContext);
        } catch (const common::IOException& exception) {
            if (!isLockContention(exception)) {
                throw;
            }
            std::this_thread::sleep_for(
                std::chrono::microseconds(common::THREAD_SLEEP_TIME_WHEN_WAITING_IN_MICROS));
        }
    }
}

bool isValidCheckpointPageRange(PageRange range, common::page_idx_t numPages) {
    if (range.startPageIdx == common::INVALID_PAGE_IDX) {
        return range.numPages == 0;
    }
    if (range.numPages == 0 || range.startPageIdx >= numPages) {
        return false;
    }
    return range.numPages <= numPages - range.startPageIdx;
}

void validateCheckpointPageRange(PageRange range, common::page_idx_t numPages,
    std::string_view name) {
    if (isValidCheckpointPageRange(range, numPages)) {
        return;
    }
    throw common::RuntimeException(std::format(
        "Cannot read checkpoint: {} page range starts at {} and spans {} pages, outside the "
        "database file with {} pages. The database may be checkpointing; please retry later.",
        std::string{name}, range.startPageIdx, range.numPages, numPages));
}

} // namespace

Checkpointer::Checkpointer(main::ClientContext& clientContext)
    : clientContext{clientContext},
      isInMemory{main::DBConfig::isDBPathInMemory(clientContext.getDatabasePath())},
      mainStorageManager{clientContext.getDatabase()->getStorageManager()} {}

Checkpointer::~Checkpointer() = default;

void Checkpointer::acquireCheckpointLocks() {
    if (isInMemory || checkpointIntentLockFile || checkpointApplyLockFile) {
        return;
    }
    const auto databasePath = clientContext.getDatabasePath();
    checkpointIntentLockFile = acquireCheckpointWriteLock(clientContext,
        StorageUtils::getCheckpointIntentLockFilePath(databasePath));
    checkpointApplyLockFile = acquireCheckpointWriteLock(clientContext,
        StorageUtils::getCheckpointApplyLockFilePath(databasePath));
}

void Checkpointer::releaseCheckpointLocks() noexcept {
    checkpointApplyLockFile.reset();
    checkpointIntentLockFile.reset();
    auto vfs = common::VirtualFileSystem::GetUnsafe(clientContext);
    const auto databasePath = clientContext.getDatabasePath();
    try {
        vfs->removeFileIfExists(StorageUtils::getCheckpointIntentLockFilePath(databasePath),
            &clientContext);
    } catch (...) { // NOLINT: An unlocked stale lock path carries no checkpoint state.
    }
    try {
        vfs->removeFileIfExists(StorageUtils::getCheckpointApplyLockFilePath(databasePath),
            &clientContext);
    } catch (...) { // NOLINT: An unlocked stale lock path carries no checkpoint state.
    }
}

std::vector<Checkpointer::CheckpointTarget> Checkpointer::collectCheckpointTargets() const {
    std::vector<CheckpointTarget> result;
    auto* mainCatalog = clientContext.getDatabase()->getCatalog();
    const auto requiredVersion = [&](catalog::Catalog* catalog, StorageManager* manager) {
        const auto* namespaces = catalog->getNamespaces();
        return std::max(manager->getOrInitDatabaseHeader(clientContext)->storageVersion,
            namespaces && namespaces->hasAllocatedEntries() ?
                StorageVersionInfo::STORAGE_VERSION_50 :
                StorageVersionInfo::getStorageVersion());
    };
    result.push_back(
        {mainCatalog, mainStorageManager, requiredVersion(mainCatalog, mainStorageManager)});
    for (auto* graphCatalog : clientContext.getDatabase()->getDatabaseManager()->getGraphs()) {
        if (auto* graphStorageManager = graphCatalog->getStorageManager()) {
            result.push_back({graphCatalog, graphStorageManager,
                requiredVersion(graphCatalog, graphStorageManager)});
        }
    }
    return result;
}

PageRange Checkpointer::serializeCatalog(const catalog::Catalog& catalog,
    StorageManager& storageManager) {
    auto catalogWriter =
        std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
    common::Serializer catalogSerializer(catalogWriter);
    for (const auto& target : checkpointTargets) {
        if (target.catalog == &catalog) {
            catalogSerializer.setStorageVersion(target.storageVersion);
            break;
        }
    }
    catalog.serialize(catalogSerializer);
    auto pageAllocator = storageManager.getDataFH()->getPageManager();
    return catalogWriter->flush(*pageAllocator, storageManager.getShadowFile());
}

PageRange Checkpointer::serializeCatalogSnapshot(const catalog::Catalog& catalog,
    StorageManager& storageManager) {
    auto catalogWriter =
        std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
    common::Serializer catalogSerializer(catalogWriter);
    for (const auto& target : checkpointTargets) {
        if (target.catalog == &catalog) {
            catalogSerializer.setStorageVersion(target.storageVersion);
            break;
        }
    }
    catalog.serializeSnapshot(catalogSerializer, snapshotTS);
    auto pageAllocator = storageManager.getDataFH()->getPageManager();
    return catalogWriter->flush(*pageAllocator, storageManager.getShadowFile());
}

PageRange Checkpointer::serializeMetadataSnapshot(const catalog::Catalog& catalog,
    StorageManager& storageManager) {
    auto metadataWriter =
        std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
    common::Serializer metadataSerializer(metadataWriter);
    const transaction::Transaction snapshotTxn(transaction::TransactionType::CHECKPOINT,
        transaction::Transaction::DUMMY_TRANSACTION_ID, snapshotTS);
    storageManager.serialize(catalog, snapshotTxn, &clientContext, metadataSerializer);

    auto& pageManager = *storageManager.getDataFH()->getPageManager();
    const auto pagesForPageManager = pageManager.estimatePagesNeededForSerialize();
    auto pageAllocator = storageManager.getDataFH()->getPageManager();
    const auto allocatedPages = pageAllocator->allocatePageRange(
        metadataWriter->getNumPagesToFlush() + pagesForPageManager);
    pageManager.serialize(metadataSerializer);

    metadataWriter->flush(allocatedPages, pageAllocator->getDataFH(),
        storageManager.getShadowFile());
    return allocatedPages;
}

PageRange Checkpointer::serializeMetadata(const catalog::Catalog& catalog,
    StorageManager& storageManager) {
    auto metadataWriter =
        std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
    common::Serializer metadataSerializer(metadataWriter);
    storageManager.serialize(catalog, &clientContext, metadataSerializer);

    // We need to preallocate the pages for the page manager before we actually serialize it,
    // this is because the page manager needs to track the pages used for itself.
    // The number of pages needed for the page manager should only decrease after making an
    // additional allocation, so we just calculate the number of pages needed to serialize the
    // current state of the page manager.
    // Thus, it is possible that we allocate an extra page that we won't end up writing to when we
    // flush the metadata writer. This may cause a discrepancy between the number of tracked pages
    // and the number of physical pages in the file but shouldn't cause any actual incorrect
    // behavior in the database.
    auto& pageManager = *storageManager.getDataFH()->getPageManager();
    const auto pagesForPageManager = pageManager.estimatePagesNeededForSerialize();
    auto pageAllocator = storageManager.getDataFH()->getPageManager();
    const auto allocatedPages = pageAllocator->allocatePageRange(
        metadataWriter->getNumPagesToFlush() + pagesForPageManager);
    pageManager.serialize(metadataSerializer);

    metadataWriter->flush(allocatedPages, pageAllocator->getDataFH(),
        storageManager.getShadowFile());
    return allocatedPages;
}

void Checkpointer::writeCheckpoint() {
    if (isInMemory) {
        return;
    }

    acquireCheckpointLocks();
    checkpointTargets = collectCheckpointTargets();
    headerPageRangesWritten.clear();

    for (const auto& target : checkpointTargets) {
        const auto rotated = target.storageManager == mainStorageManager &&
                             target.storageManager->getWAL().rotateForCheckpoint(&clientContext);
        walRotatedByManager[target.storageManager] = rotated;
        walRotated = walRotated || rotated;
    }

    auto databaseHeader = *mainStorageManager->getOrInitDatabaseHeader(clientContext);
    const auto oldStorageVersion = databaseHeader.getCatalogStorageVersion();
    databaseHeader.storageVersion = checkpointTargets.front().storageVersion;
    databaseHeader.catalogStorageVersion =
        databaseHeader.storageVersion >= StorageVersionInfo::STORAGE_VERSION_50 ?
            databaseHeader.storageVersion :
            0;
    hasStorageVersionUpgrade = oldStorageVersion != databaseHeader.storageVersion;
    bool localHasStorageChanges = checkpointStorage();
    serializeCatalogAndMetadata(databaseHeader, localHasStorageChanges);
    // Durable-before-commit ordering for partition child files (see persistPartitionChildFiles).
    persistPartitionChildFiles();
    databaseHeader.dataFileNumPages = mainStorageManager->getDataFH()->getNumPages();
    writeDatabaseHeader(databaseHeader);
    flushGraphShadowFiles();
    logCheckpointAndApplyShadowPages(walRotatedByManager.at(mainStorageManager));
    applyGraphShadowPages();

    // Snapshot versions while the write gate is still held.
    for (const auto& target : checkpointTargets) {
        catalogVersionAtCheckpointByCatalog[target.catalog] = target.catalog->getVersion();
        pageManagerVersionAtCheckpointByManager[target.storageManager] =
            target.storageManager->getDataFH()->getPageManager()->getVersion();
    }
    catalogVersionAtCheckpoint =
        catalogVersionAtCheckpointByCatalog[clientContext.getDatabase()->getCatalog()];
    pageManagerVersionAtCheckpoint = pageManagerVersionAtCheckpointByManager[mainStorageManager];

    postCheckpointCleanup();
}

void Checkpointer::beginCheckpoint(common::transaction_t snapshotTimestamp,
    common::transaction_t retentionHorizon_, std::vector<common::transaction_t> openStartTSs_,
    common::transaction_t pinningTxnID_) {
    if (isInMemory) {
        return;
    }

    acquireCheckpointLocks();
    snapshotTS = snapshotTimestamp;
    retentionHorizon = retentionHorizon_;
    openStartTSs = std::move(openStartTSs_);
    pinningTxnID = pinningTxnID_;
    checkpointTargets = collectCheckpointTargets();
    headerPageRangesWritten.clear();

    // A held-open reader pins the WAL: rotating now would orphan the frozen records its
    // snapshot may still need, and the next checkpoint refuses to overwrite a leftover
    // frozen WAL. The checkpoint proceeds without rotation; the CHECKPOINT record lands in
    // the active WAL and retirement below is skipped the same way.
    // Independently, an active WAL that already holds a CHECKPOINT record (left by an
    // earlier pinned checkpoint) is never rotated into a frozen WAL: the frozen recovery
    // path requires the CHECKPOINT record to be final, so a rotated mid-file CHECKPOINT
    // would break crash recovery. The record stays in the active WAL, whose recovery
    // replays the suffix after the last CHECKPOINT.
    const bool pinWAL = retentionHorizon != common::INVALID_TRANSACTION;
    const bool activeWALHasCheckpoint = mainStorageManager->getWAL().mayHaveCheckpointRecord();
    for (const auto& target : checkpointTargets) {
        const auto rotated = !pinWAL && !activeWALHasCheckpoint &&
                             target.storageManager == mainStorageManager &&
                             target.storageManager->getWAL().rotateForCheckpoint(&clientContext);
        walRotatedByManager[target.storageManager] = rotated;
        walRotated = walRotated || rotated;
    }

    checkpointHeader = *mainStorageManager->getOrInitDatabaseHeader(clientContext);
    const auto oldStorageVersion = checkpointHeader.getCatalogStorageVersion();
    checkpointHeader.storageVersion = checkpointTargets.front().storageVersion;
    checkpointHeader.catalogStorageVersion =
        checkpointHeader.storageVersion >= StorageVersionInfo::STORAGE_VERSION_50 ?
            checkpointHeader.storageVersion :
            0;
    hasStorageVersionUpgrade = oldStorageVersion != checkpointHeader.storageVersion;

    // Capture versions while the write gate is still held.
    for (const auto& target : checkpointTargets) {
        catalogVersionAtCheckpointByCatalog[target.catalog] = target.catalog->getVersion();
        pageManagerVersionAtCheckpointByManager[target.storageManager] =
            target.storageManager->getDataFH()->getPageManager()->getVersion();
        tableEpochWatermarksByManager[target.storageManager] =
            target.storageManager->captureChangeEpochs();
    }
    // Partition children are checkpointed through the main storage manager; their epoch
    // watermarks must be captured under the write gate too so snapshot isolation covers
    // writes routed to per-partition files.
    if (auto* dbManager = main::DatabaseManager::Get(clientContext)) {
        auto& mainWatermarks = tableEpochWatermarksByManager[mainStorageManager];
        for (auto* sm : dbManager->getPartitionStorageRegistry()->getAllManagers()) {
            for (const auto& [tableID, epoch] : sm->captureChangeEpochs()) {
                mainWatermarks.emplace(tableID, epoch);
            }
        }
    }
    catalogVersionAtCheckpoint =
        catalogVersionAtCheckpointByCatalog[clientContext.getDatabase()->getCatalog()];
    pageManagerVersionAtCheckpoint = pageManagerVersionAtCheckpointByManager[mainStorageManager];
    tableEpochWatermarks = tableEpochWatermarksByManager[mainStorageManager];
}

void Checkpointer::checkpointStoragePhase() {
    if (isInMemory) {
        return;
    }
    hasStorageChanges = checkpointStorage();
}

void Checkpointer::persistPartitionChildFiles() {
    if (isInMemory) {
        return;
    }
    auto* dbManager = main::DatabaseManager::Get(clientContext);
    if (dbManager == nullptr) {
        return;
    }
    for (auto* sm : dbManager->getPartitionStorageRegistry()->getAllManagers()) {
        auto* dataFH = sm->getDataFH();
        auto& pageManager = *dataFH->getPageManager();
        // Serialize the child's page manager into its own file through its shadow file,
        // mirroring how the main file persists its metadata. The child's table metadata
        // itself is serialized through the main file's stream; only the free-space state
        // lives here.
        auto writer = std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
        common::Serializer ser(writer);
        const auto pagesForPageManager = pageManager.estimatePagesNeededForSerialize();
        const auto allocatedPages =
            pageManager.allocatePageRange(writer->getNumPagesToFlush() + pagesForPageManager);
        // The child's header phase, handed back like the main file's if the checkpoint fails
        // (rollbackHeaderPageRanges).
        headerPageRangesWritten[sm].push_back(allocatedPages);
        pageManager.serialize(ser);
        writer->flush(allocatedPages, pageManager.getDataFH(), sm->getShadowFile());

        auto header = *sm->getOrInitDatabaseHeader(clientContext);
        header.freeMetadataPageRange(pageManager);
        header.metadataPageRange = allocatedPages;
        header.dataFileNumPages = dataFH->getNumPages();
        writeDatabaseHeaderToStorage(clientContext, header, *sm);
        // Durable BEFORE the main database's commit point (see comment in checkpointer.h).
        sm->getShadowFile().flushAll(mainStorageManager->getOrInitDatabaseID(clientContext));
    }
}

void Checkpointer::finishCheckpoint() {
    if (isInMemory) {
        return;
    }
    // NOTE: The write gate is held from beginCheckpoint() until the checkpoint completes or is
    // rolled back (see TransactionManager::checkpointNoLock()), so no write transaction commits
    // in between. serializeCatalogAndMetadata() still uses snapshotTS > 0 to choose
    // serializeCatalogSnapshot(), which serializes only catalog entries whose commit timestamp is
    // <= snapshotTS.
    serializeCatalogAndMetadata(checkpointHeader, hasStorageChanges);
    // Durable-before-commit ordering for partition child files (see persistPartitionChildFiles).
    persistPartitionChildFiles();
    checkpointHeader.dataFileNumPages = mainStorageManager->getDataFH()->getNumPages();
    writeDatabaseHeader(checkpointHeader);
    flushGraphShadowFiles();
    logCheckpointAndApplyShadowPages(walRotatedByManager.at(mainStorageManager));
    applyGraphShadowPages();
}

void Checkpointer::postCheckpointCleanup(bool canResetPageManagerToCurrent) try {
    if (isInMemory) {
        return;
    }
    mainStorageManager->finalizeCheckpoint(clientContext);
    for (const auto& target : checkpointTargets) {
        target.storageManager->setUncommittedCheckpointStorage(false);
        if (target.storageManager == mainStorageManager) {
            continue;
        }
        target.storageManager->finalizeCheckpoint(clientContext);
    }
    // Finalize partition children: their allocations were committed when the main header was
    // written and their shadow pages applied. Their tables publish what the checkpoint staged
    // too, as the main file's do: a primary-key index that never publishes keeps its inserts
    // pending, and every later checkpoint merges them into the index again.
    if (auto* dbManager = main::DatabaseManager::Get(clientContext)) {
        for (auto* sm : dbManager->getPartitionStorageRegistry()->getAllManagers()) {
            sm->finalizeCheckpoint(clientContext);
        }
    }
    auto bufferManager = MemoryManager::Get(clientContext)->getBufferManager();

    for (const auto& target : checkpointTargets) {
        if (catalogVersionAtCheckpointByCatalog.contains(target.catalog)) {
            target.catalog->resetVersion(catalogVersionAtCheckpointByCatalog[target.catalog]);
        }
        const auto walRotated = walRotatedByManager.at(target.storageManager);
        const auto hasPostCheckpointWAL =
            walRotated && target.storageManager->getWAL().getFileSize() > 0;
        if (pageManagerVersionAtCheckpointByManager.contains(target.storageManager)) {
            auto* pageManager = target.storageManager->getDataFH()->getPageManager();
            if (hasPostCheckpointWAL || !canResetPageManagerToCurrent) {
                pageManager->resetVersion(
                    pageManagerVersionAtCheckpointByManager[target.storageManager]);
            } else {
                pageManager->resetVersion();
            }
        }
    }
    // The snapshot horizon pins the WAL alongside the version chains: retirement is
    // skipped while a reader is open and resumes at the next unpinned checkpoint. With no
    // transaction open every path below is exactly as before.
    const bool pinWALRetirement = retentionHorizon != common::INVALID_TRANSACTION;
    for (const auto& target : checkpointTargets) {
        if (target.storageManager == mainStorageManager) {
            continue;
        }
        if (pinWALRetirement) {
            continue;
        }
        target.storageManager->getWAL().retireFrozenWAL();
        target.storageManager->getWAL().retireActiveWAL();
    }
    const auto mainWALRotated = walRotatedByManager.at(mainStorageManager);
    beforeWALRetirement(mainWALRotated);
    if (!pinWALRetirement) {
        if (mainWALRotated) {
            mainStorageManager->getWAL().retireFrozenWAL();
        } else {
            mainStorageManager->getWAL().retireActiveWAL();
        }
        onWALRetired(mainWALRotated);
    }
    // Durability marker for pinned checkpoints: the active WAL holds CHECKPOINT records with no
    // rotation. Written before the shadow files are removed so that no crash leaves the WAL
    // ending in this CHECKPOINT record without a shadow file and without the marker, which
    // recovery has to treat as an out-of-band loss and refuse. It records where this checkpoint's
    // record ends: that is what tells recovery, once a later checkpoint has created its own
    // shadow file behind the record, that the record's checkpoint is complete and the shadow
    // belongs to another one. An unpinned checkpoint retires the WAL and removes the marker last.
    const auto markerPath =
        StorageUtils::getPinnedCheckpointMarkerPath(mainStorageManager->getDatabasePath());
    auto* vfs = common::VirtualFileSystem::GetUnsafe(clientContext);
    if (pinWALRetirement) {
        auto markerFile = vfs->openFile(markerPath,
            common::FileOpenFlags(
                common::FileFlags::WRITE | common::FileFlags::CREATE_IF_NOT_EXISTS),
            &clientContext);
        const auto markerContent = StorageUtils::serializePinnedCheckpointMarker(
            mainStorageManager->getWAL().getFileSize());
        markerFile->writeFile(markerContent.data(), markerContent.size(), 0);
        markerFile->truncate(markerContent.size());
        markerFile->syncFile();
        markerFile.reset();
        vfs->syncParentDirectory(markerPath);
    }
    beforeShadowCleanup();
    for (const auto& target : checkpointTargets) {
        target.storageManager->getShadowFile().clear(*bufferManager, false);
        target.storageManager->getShadowFile().reset();
    }
    if (auto* dbManager = main::DatabaseManager::Get(clientContext)) {
        for (auto* sm : dbManager->getPartitionStorageRegistry()->getAllManagers()) {
            if (sm->getShadowFile().hasShadowingFH()) {
                sm->getShadowFile().clear(*bufferManager, false);
                sm->getShadowFile().reset();
            }
        }
    }
    vfs->syncParentDirectory(
        StorageUtils::getShadowFilePath(mainStorageManager->getDatabasePath()));
    afterShadowCleanup();
    if (!pinWALRetirement) {
        vfs->removeFileIfExists(markerPath, &clientContext);
        vfs->syncParentDirectory(markerPath);
    }
    bufferManager->removeEvictedCandidates();
    releaseCheckpointLocks();
} catch (const std::exception& e) {
    mainStorageManager->getWAL().poison(std::format("Checkpoint cleanup failed: {}", e.what()));
    throw common::RuntimeException(std::format(
        "Checkpoint cleanup failed; the database refuses further writes until restart. Original "
        "error: {}",
        e.what()));
} catch (...) {
    mainStorageManager->getWAL().poison("Checkpoint cleanup failed: unknown exception");
    throw common::RuntimeException(
        "Checkpoint cleanup failed; the database refuses further writes until restart. Original "
        "error: unknown exception");
}

bool Checkpointer::checkpointStorage() {
    bool hasChanges = false;
    for (const auto& target : checkpointTargets) {
        auto pageAllocator = target.storageManager->getDataFH()->getPageManager();
        bool targetHasChanges;
        if (snapshotTS > 0) {
            const transaction::Transaction snapshotTxn(transaction::TransactionType::CHECKPOINT,
                transaction::Transaction::DUMMY_TRANSACTION_ID, snapshotTS);
            targetHasChanges =
                target.storageManager->checkpoint(&clientContext, *target.catalog, snapshotTxn,
                    *pageAllocator, tableEpochWatermarksByManager.at(target.storageManager),
                    retentionHorizon, openStartTSs);
        } else {
            targetHasChanges =
                target.storageManager->checkpoint(&clientContext, *target.catalog, *pageAllocator);
        }
        // A failed checkpoint's storage changes are this one's to commit (see
        // StorageManager::hasUncommittedCheckpointStorage).
        targetHasChanges =
            targetHasChanges || target.storageManager->hasUncommittedCheckpointStorage();
        storageChangesByManager[target.storageManager] = targetHasChanges;
        hasChanges = targetHasChanges || hasChanges;
    }
    return hasChanges;
}

void Checkpointer::serializeCatalogAndMetadata(DatabaseHeader& databaseHeader,
    bool storageChanges) {
    // IMPORTANT: Always use the main database's catalog, not Catalog::Get()
    // which might return a graph's catalog if a default graph is set!
    const auto catalog = clientContext.getDatabase()->getCatalog();
    auto* dataFH = mainStorageManager->getDataFH();
    const bool useSnapshot = snapshotTS > 0;

    auto& mainRangesWritten = headerPageRangesWritten[mainStorageManager];
    if (databaseHeader.catalogPageRange.startPageIdx == common::INVALID_PAGE_IDX ||
        catalog->changedSinceLastCheckpoint() || hasStorageVersionUpgrade) {
        const auto catalogPageRange = useSnapshot ?
                                          serializeCatalogSnapshot(*catalog, *mainStorageManager) :
                                          serializeCatalog(*catalog, *mainStorageManager);
        mainRangesWritten.push_back(catalogPageRange);
        databaseHeader.updateCatalogPageRange(*dataFH->getPageManager(), catalogPageRange);
    }
    if (databaseHeader.metadataPageRange.startPageIdx == common::INVALID_PAGE_IDX ||
        storageChanges || catalog->changedSinceLastCheckpoint() ||
        dataFH->getPageManager()->changedSinceLastCheckpoint()) {
        databaseHeader.freeMetadataPageRange(*dataFH->getPageManager());
        databaseHeader.metadataPageRange =
            useSnapshot ? serializeMetadataSnapshot(*catalog, *mainStorageManager) :
                          serializeMetadata(*catalog, *mainStorageManager);
        mainRangesWritten.push_back(databaseHeader.metadataPageRange);
    }

    for (const auto& target : checkpointTargets) {
        if (target.storageManager == mainStorageManager) {
            continue;
        }
        auto graphHeader = *target.storageManager->getOrInitDatabaseHeader(clientContext);
        const bool graphVersionUpgrade =
            graphHeader.getCatalogStorageVersion() != target.storageVersion;
        graphHeader.storageVersion = target.storageVersion;
        graphHeader.catalogStorageVersion =
            graphHeader.storageVersion >= StorageVersionInfo::STORAGE_VERSION_50 ?
                graphHeader.storageVersion :
                0;
        auto* graphDataFH = target.storageManager->getDataFH();
        const auto graphStorageChanges = storageChangesByManager.at(target.storageManager);
        auto& graphRangesWritten = headerPageRangesWritten[target.storageManager];
        if (graphHeader.catalogPageRange.startPageIdx == common::INVALID_PAGE_IDX ||
            target.catalog->changedSinceLastCheckpoint() || hasStorageVersionUpgrade ||
            graphVersionUpgrade) {
            const auto catalogPageRange =
                useSnapshot ? serializeCatalogSnapshot(*target.catalog, *target.storageManager) :
                              serializeCatalog(*target.catalog, *target.storageManager);
            graphRangesWritten.push_back(catalogPageRange);
            graphHeader.updateCatalogPageRange(*graphDataFH->getPageManager(), catalogPageRange);
        }
        if (graphHeader.metadataPageRange.startPageIdx == common::INVALID_PAGE_IDX ||
            graphStorageChanges || target.catalog->changedSinceLastCheckpoint() ||
            graphDataFH->getPageManager()->changedSinceLastCheckpoint()) {
            graphHeader.freeMetadataPageRange(*graphDataFH->getPageManager());
            graphHeader.metadataPageRange =
                useSnapshot ? serializeMetadataSnapshot(*target.catalog, *target.storageManager) :
                              serializeMetadata(*target.catalog, *target.storageManager);
            graphRangesWritten.push_back(graphHeader.metadataPageRange);
        }
        graphHeader.dataFileNumPages = graphDataFH->getNumPages();
        writeDatabaseHeaderToStorage(clientContext, graphHeader, *target.storageManager);
    }
}

void Checkpointer::writeDatabaseHeader(const DatabaseHeader& header) {
    writeDatabaseHeaderToStorage(clientContext, header, *mainStorageManager);
}

void Checkpointer::beforeWALRetirement(bool) {}

void Checkpointer::onWALRetired(bool) {}

void Checkpointer::beforeShadowCleanup() {}

void Checkpointer::afterShadowCleanup() {}

void Checkpointer::beforeGraphShadowApply(StorageManager&) {}

void Checkpointer::logCheckpointAndApplyShadowPages(bool walRotated_) {
    auto& shadowFile = mainStorageManager->getShadowFile();
    shadowFile.flushAll(mainStorageManager->getOrInitDatabaseID(clientContext));
    auto* vfs = common::VirtualFileSystem::GetUnsafe(clientContext);
    vfs->syncParentDirectory(
        StorageUtils::getShadowFilePath(mainStorageManager->getDatabasePath()));
    auto& wal = mainStorageManager->getWAL();
    if (walRotated_) {
        wal.logAndFlushCheckpointToFrozen(&clientContext);
    } else {
        wal.logAndFlushCheckpoint(&clientContext);
    }
    shadowFile.applyShadowPages(*mainStorageManager, clientContext);
    applyShadowPagesForPartitionChildren();
}

void Checkpointer::flushGraphShadowFiles() {
    const auto ownerDatabaseID = mainStorageManager->getOrInitDatabaseID(clientContext);
    for (const auto& target : checkpointTargets) {
        if (target.storageManager != mainStorageManager) {
            target.storageManager->getShadowFile().flushAll(ownerDatabaseID);
        }
    }
}

void Checkpointer::applyGraphShadowPages() {
    for (const auto& target : checkpointTargets) {
        if (target.storageManager != mainStorageManager) {
            beforeGraphShadowApply(*target.storageManager);
            target.storageManager->getShadowFile().applyShadowPages(*target.storageManager,
                clientContext);
        }
    }
}

// Partition children keep their own data files and shadow files but no WAL (the main database
// WAL stays the single logical WAL); their shadow pages are applied directly here.
void Checkpointer::applyShadowPagesForPartitionChildren() {
    if (isInMemory) {
        return;
    }
    auto* dbManager = main::DatabaseManager::Get(clientContext);
    if (dbManager == nullptr) {
        return;
    }
    for (auto* sm : dbManager->getPartitionStorageRegistry()->getAllManagers()) {
        auto& shadowFile = sm->getShadowFile();
        if (!shadowFile.hasShadowingFH()) {
            continue;
        }
        shadowFile.applyShadowPages(*sm, clientContext);
        sm->getDataFH()->flushAllDirtyPagesInFrames();
    }
}

void Checkpointer::rollback() {
    if (isInMemory) {
        return;
    }
    // The pages the checkpoint freed stay freed, but for those of a header that stays in place
    // (and those of a CSR group that restored its chunks, see CSRNodeGroup::checkpoint): the
    // storage that named the others has moved on to new pages or is gone, and nothing undoes
    // that here.
    rollbackHeaderPageRanges();
    for (const auto& target : checkpointTargets) {
        target.storageManager->rollbackCheckpoint(*target.catalog, &clientContext);
        // The tables the storage phase got to are skipped by the retry, whose image must still
        // name their new storage: it rewrites the metadata, which holds that of the partition
        // children too. Set whether or not the storage phase began; a rewrite more is harmless.
        target.storageManager->setUncommittedCheckpointStorage(true);
    }
    // The shadow files stay, the partition children's like the main file's: they hold the in-place
    // updates of the tables the storage phase got to, which the retry skips and whose shadow pages
    // it applies. Recovery discards them unless a checkpoint record is durable, and with one this
    // rollback does not run (TransactionManager::checkpointNoLock).
    // Move frozen records back into the active WAL. Otherwise a retry either leaves the frozen WAL
    // behind (to be replayed again over the retry's checkpoint) or overwrites it with a newer WAL.
    // This never throws: if the rename fails, the frozen WAL stays for recovery to replay.
    for (const auto& [storageManager, rotated] : walRotatedByManager) {
        if (rotated) {
            storageManager->getWAL().undoRotationForCheckpoint();
        }
    }
    releaseCheckpointLocks();
}

void Checkpointer::rollbackHeaderPageRanges() {
    // The header phase frees the catalog and metadata ranges a header names before the header
    // that names their replacements is set (setDatabaseHeader). A header still in place names
    // them again, and the next checkpoint frees them a second time, possibly after they were
    // reused: so their frees are taken back, and the ranges written for the header that never
    // got set, named by nothing, are freed. A header that did get set names the new ranges, and
    // the old ones stay freed.
    const auto isSameRange = [](const PageRange& a, const PageRange& b) {
        return a.startPageIdx == b.startPageIdx && a.numPages == b.numPages;
    };
    for (const auto& [storageManager, rangesWritten] : headerPageRangesWritten) {
        const auto* header = storageManager->getOrInitDatabaseHeader(clientContext);
        auto& pageManager = *storageManager->getDataFH()->getPageManager();
        for (const auto& range : {header->catalogPageRange, header->metadataPageRange}) {
            if (range.startPageIdx != common::INVALID_PAGE_IDX) {
                pageManager.revokeFreedPageRange(range);
            }
        }
        for (const auto& range : rangesWritten) {
            if (range.numPages > 0 && !isSameRange(range, header->catalogPageRange) &&
                !isSameRange(range, header->metadataPageRange)) {
                pageManager.freePageRange(range);
            }
        }
    }
    headerPageRangesWritten.clear();
}

bool Checkpointer::canAutoCheckpoint(const main::ClientContext& clientContext,
    const transaction::Transaction& transaction) {
    if (clientContext.isInMemory()) {
        return false;
    }
    if (!clientContext.getDBConfig()->autoCheckpoint) {
        return false;
    }
    if (transaction.isRecovery()) {
        // Recovery transactions are not allowed to trigger auto checkpoint.
        return false;
    }
    if (transaction.hasDroppedTableStorage()) {
        // A dropped table keeps its storage, and the buffer-pool memory behind it, until a
        // checkpoint reclaims it (StorageManager::reclaimDroppedTables). The WAL a DROP writes
        // is tiny, so the size threshold below would let DROP/CREATE cycles fill the buffer pool
        // long before it triggers.
        return true;
    }
    auto wal = &clientContext.getDatabase()->getStorageManager()->getWAL();
    const auto expectedSize = transaction.getLocalWAL().getSize() + wal->getFileSize();
    return expectedSize > clientContext.getDBConfig()->checkpointThreshold;
}

void Checkpointer::readCheckpoint(bool applyPartitionCheckpointShadows,
    std::optional<common::uuid> legacyCheckpointDatabaseID, bool checkpointBundle) {
    // IMPORTANT: Use the main database's storage manager, NOT StorageManager::Get() which
    // returns the graph's storage manager if a default graph exists!
    auto storageManager = clientContext.getDatabase()->getStorageManager();
    storageManager->initDataFileHandle(common::VirtualFileSystem::GetUnsafe(clientContext),
        &clientContext);
    if (!isInMemory && storageManager->getDataFH()->getNumPages() > 0) {
        readCheckpoint(&clientContext, clientContext.getDatabase()->getCatalog(), storageManager,
            applyPartitionCheckpointShadows, legacyCheckpointDatabaseID, checkpointBundle);
    }
    extension::ExtensionManager::Get(clientContext)->autoLoadLinkedExtensions(&clientContext);
}

void Checkpointer::readCheckpoint(main::ClientContext* context, catalog::Catalog* catalog,
    StorageManager* storageManager, bool applyPartitionCheckpointShadows,
    std::optional<common::uuid> legacyCheckpointDatabaseID, bool checkpointBundle) {
    auto fileInfo = storageManager->getDataFH()->getFileInfo();
    auto reader = std::make_unique<common::BufferedFileReader>(*fileInfo);
    common::Deserializer deSer(std::move(reader));
    auto currentHeader = std::make_unique<DatabaseHeader>(DatabaseHeader::deserialize(deSer));
    const auto numPages = storageManager->getDataFH()->getNumPages();
    validateCheckpointPageRange(currentHeader->catalogPageRange, numPages, "catalog");
    validateCheckpointPageRange(currentHeader->metadataPageRange, numPages, "metadata");
    if (currentHeader->dataFileNumPages != 0 && currentHeader->dataFileNumPages > numPages) {
        throw common::RuntimeException(std::format(
            "Cannot read checkpoint: header expects {} database pages, but the file has {} pages. "
            "The database may be checkpointing; please retry later.",
            currentHeader->dataFileNumPages, numPages));
    }
    // If the catalog page range is invalid, it means there is no catalog to read; thus, the
    // database is empty.
    if (currentHeader->catalogPageRange.startPageIdx != common::INVALID_PAGE_IDX) {
        deSer.getReader()->cast<common::BufferedFileReader>()->resetReadOffset(
            currentHeader->catalogPageRange.startPageIdx * common::RIAG_PAGE_SIZE);
        catalog->deserialize(deSer);
        auto* partitionRegistry = PartitionStorageRegistry::Get(context);
        partitionRegistry->openAllChildren(context, *catalog, applyPartitionCheckpointShadows);
        if (applyPartitionCheckpointShadows) {
            partitionRegistry->replayCheckpointShadows(context, legacyCheckpointDatabaseID,
                checkpointBundle);
        }
        deSer.getReader()->cast<common::BufferedFileReader>()->resetReadOffset(
            currentHeader->metadataPageRange.startPageIdx * common::RIAG_PAGE_SIZE);
        storageManager->deserialize(context, catalog, deSer);
        storageManager->getDataFH()->getPageManager()->deserialize(deSer);
        storageManager->getDataFH()->getPageManager()->reclaimTailPagesIfNeeded(
            currentHeader->dataFileNumPages);
    }
    storageManager->setDatabaseHeader(std::move(currentHeader));
}

} // namespace storage
} // namespace riag
