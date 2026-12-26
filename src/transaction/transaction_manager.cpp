// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "transaction_manager.h"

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
}

/**
 * @brief 事务的终止（回滚）方法。
 */
void TransactionManager::abort(Transaction* txn, LogManager* log_manager) {
    // Todo:
    // 按 write_set() 中的值记录撤销写操作，释放锁，再从 txn_map_ 移除事务。
}
