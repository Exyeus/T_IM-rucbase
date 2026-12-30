// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "transaction_manager.h"
#include <algorithm>
#include "common/errors.h"
#include "system/sm_manager.h"
#include "concurrency/lock_manager.h"


/**
 * @brief 创建新事务并由 *this 独占。
 * @note 不要从外部传入 Transaction*。所有事务都必须由本函数 make_unique 后放入 txn_map_。
 */
Transaction* TransactionManager::begin(LogManager* log_manager) {
    // Todo:
    // 1. 分配新的 txn_id，make_unique<Transaction>。
    // 2. 把 unique_ptr 移入 txn_map_。
    // 3. 返回表中的借用指针。

    std::scoped_lock guard(latch_);
    // Transaction(txn_id_t txn_id, IsolationLevel isolation_level = IsolationLevel::SERIALIZABLE)
    // if (log_manager == nullptr) {
    //     throw InternalError("Invalid log manager");
    // } AI 大人说是目前不一定用得到 logmgr

    txn_id_t new_txn_id = next_txn_id_;

    // 不管了, 先使用默认的隔离级别吧

    auto new_txn_ptr = std::make_unique<Transaction>(
        new_txn_id, IsolationLevel::SERIALIZABLE
    );

    // 为了 2PL, 设置成 GROWING
    new_txn_ptr->set_state(TransactionState::GROWING);
    txn_map_[new_txn_id] = std::move(new_txn_ptr);

    next_txn_id_++;

    return txn_map_.at(new_txn_id).get();
}

/**
 * @brief 事务的提交方法。
 */
void TransactionManager::commit(Transaction* txn, LogManager* log_manager) {
    // Todo:
    // 释放锁，清理写集，将事务从 txn_map_ 移除（unique_ptr 析构即释放对象）。

    if (txn == nullptr) {
        throw InternalError("Invalid transaction");
    }

    txn_id_t txn_id = txn->get_transaction_id();

    std::scoped_lock guard{latch_};

    // 第一阶段：优先释放 Record 锁
    // 这个性能...或许有更好办法/采用更好数据结构?
    while (true) {
        auto it = std::find_if(
            txn->lock_set().begin(),
            txn->lock_set().end(),
            [](const LockDataId& id) {
                return id.type_ == LockDataType::RECORD;
            }
        );

        if (it == txn->lock_set().end()) {
            break;  // 已经没有 Record 锁
        }

        // unlock 会删除 lock_set 中的元素，
        // 所以先复制 LockDataId，之后不再使用 it。
        LockDataId lockid = *it;

        if (!lock_manager_->unlock(txn, lockid)) {
            throw InternalError("failed unlock transaction lock");
        }
    }

    // 第二阶段：释放剩余的 Table 锁
    while (!txn->lock_set().empty()) {
        LockDataId lockid = *txn->lock_set().begin();

        if (!lock_manager_->unlock(txn, lockid)) {
            throw InternalError("failed unlock transaction lock");
        }
    }

    txn->write_set().clear();

    txn->set_state(TransactionState::COMMITTED);

    txn_map_.erase(txn_id);
}

/**
 * @brief 事务的终止（回滚）方法。
 */
void TransactionManager::abort(Transaction* txn, LogManager* log_manager) {
    // Todo:
    // 按 write_set() 中的值记录撤销写操作，释放锁，再从 txn_map_ 移除事务。
    if (txn == nullptr) {
        throw InternalError("Invalid transaction");
    }

    std::scoped_lock guard{latch_}; // 上锁
    const txn_id_t txn_id = txn->get_transaction_id();

    // 检查该事务是否仍由事务管理器持有
    auto txn_it = txn_map_.find(txn_id);
    if (txn_it == txn_map_.end() || txn_it->second.get() != txn) {
        throw InternalError("Transaction not found");
    }

    // 1. 逆序 Undo
    // 每成功撤销一项，就从 write_set 中移除一项。
    while (!txn->write_set().empty()) {
        const auto& write = txn->write_set().back();

        auto fh_it = sm_manager_->fhs_.find(write.table_name());
        if (fh_it == sm_manager_->fhs_.end()) {
            throw InternalError("Table handle not found during abort");
        }

        auto* fh = fh_it->second.get();
        const Rid& rid = write.rid();

        // 插入->删除
        // 删除->从写集里面找出来又插入
        // 更新->从写集里面找出来旧值又插回去.
        switch (write.write_type()) {
            case WType::INSERT_TUPLE:
                // Undo INSERT：删除新插入的记录
                fh->delete_record(rid, nullptr);
                break;

            case WType::DELETE_TUPLE:
                // Undo DELETE：恢复原始 RID 和旧记录
                fh->insert_record(rid, write.record().data);
                break;

            case WType::UPDATE_TUPLE:
                // Undo UPDATE：恢复更新前的记录值
                fh->update_record(rid, write.record().data, nullptr);
                break;

            default:
                throw InternalError("Unknown write operation");
        }

        txn->write_set().pop_back();
    }

    // 2. 先释放 Record 锁
    while (true) {
        auto it = std::find_if(
            txn->lock_set().begin(),
            txn->lock_set().end(),
            [](const LockDataId& id) {
                return id.type_ == LockDataType::RECORD;
            }
        );

        if (it == txn->lock_set().end()) {
            break;
        }

        LockDataId lockid = *it;

        if (!lock_manager_->unlock(txn, lockid)) {
            throw InternalError("Failed to unlock record");
        }
    }

    // 3. 释放剩余 Table 锁
    while (!txn->lock_set().empty()) {
        LockDataId lockid = *txn->lock_set().begin();

        if (!lock_manager_->unlock(txn, lockid)) {
            throw InternalError("Failed to unlock table");
        }
    }

    // 4. 更新状态，销毁事务
    txn->set_state(TransactionState::ABORTED);
    txn_map_.erase(txn_id);

    // log_manager 暂未用于持久化日志。
}
