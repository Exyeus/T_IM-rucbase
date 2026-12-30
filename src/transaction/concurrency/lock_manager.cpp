// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "lock_manager.h"
#include "transaction/transaction.h"
#include <algorithm>

/**
 * @description: 申请行级共享锁
 * @return {bool} 加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {Rid&} rid 加锁的目标记录ID 记录所在的表的fd
 * @param {int} tab_fd
 */
bool LockManager::lock_shared_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    if (txn == nullptr) {
        throw InternalError("Invalid transaction");
    }

    // 先获取父级意向锁。
    // 不能在持有 latch_ 时调用，否则可能自死锁。
    lock_IS_on_table(txn, tab_fd);

    std::scoped_lock guard{latch_};
    const auto txn_id = txn->get_transaction_id();

    LockDataId lock_data_id(tab_fd, rid, LockDataType::RECORD);

    // 注意, 取得的是 record 级别的 lock_table_ 内成分.
    // 对于这条 record, 都有哪些锁.
    auto& queue = lock_table_[lock_data_id];

    // 行级 S 与其他事务的 S 兼容，与 X 冲突。
    for (const auto& req : queue.request_queue_) {
        if (!req.granted_) {
            continue;
        }

        if (req.txn_id_ == txn_id) {
            // 已持有 S 或 X，重复申请直接成功。
            return true;
        }

        if (req.lock_mode_ == LockMode::EXCLUSIVE) {
            throw TransactionAbortException(
                txn_id, AbortReason::DEADLOCK_PREVENTION
            );
        }
    }

    // 新增行级 S 请求
    queue.request_queue_.emplace_back(
        txn_id, LockMode::SHARED
    );
    queue.request_queue_.back().granted_ = true;

    queue.group_lock_mode_ = GroupLockMode::S;
    txn->lock_set().insert(lock_data_id);

    return true;
}

/**
 * @description: 申请行级排他锁
 * @return {bool} 加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {Rid&} rid 加锁的目标记录ID
 * @param {int} tab_fd 记录所在的表的fd
 */
bool LockManager::lock_exclusive_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    /*std::scoped_lock guard{latch_};
    if (txn == nullptr) {
        throw InternalError("Invalid Transaction");
    }
    神秘, rid 都没有了, 我怎么报出 Exception?
    if (rid == nullptr) {
        throw RecordNotFoundError({rid})
    }

    const auto txn_id = txn->get_transaction_id();

    if (txn->get_state() == TransactionState::SHRINKING) {
        throw TransactionAbortException(
            txn_id, AbortReason::LOCK_ON_SHIRINKING
        );
    }

    if (txn->get_state() != TransactionState::GROWING) {
        throw InternalError("Transaction is not in GROWING state");
    }

    LockDataId lock_data_id(tab_fd, rid, LockDataType::RECORD);
    auto& queue = lock_table_[lock_data_id];

    // 怎么获知这个整个表有什么锁?
    auto has_IS = lock_table_.find(lock_table_.begin(),
                                   lock_table_.end(), )*/
    if (txn == nullptr) {
        throw InternalError("Invalid transaction");
    }

    // 先确保父级具有 IX 权限。
    // 如果此前持有 S(table)，会尝试升级为 SIX。
    lock_IX_on_table(txn, tab_fd);

    std::scoped_lock guard{latch_};
    const auto txn_id = txn->get_transaction_id();

    LockDataId lock_data_id(tab_fd, rid, LockDataType::RECORD);
    auto& queue = lock_table_[lock_data_id];

    auto own_it = queue.request_queue_.end();

    // X 与其他事务的所有行级锁都不兼容。
    for (auto it = queue.request_queue_.begin();
         it != queue.request_queue_.end(); ++it) {

        if (!it->granted_) {
            continue;
        }

        if (it->txn_id_ == txn_id) {
            own_it = it;
            continue;
        }

        // 存在其他事务持有 S 或 X，No-Wait Abort
        throw TransactionAbortException(
            txn_id, AbortReason::DEADLOCK_PREVENTION
        );
    }

    if (own_it != queue.request_queue_.end()) {
        // 当前事务已经持有 X，直接成功。
        if (own_it->lock_mode_ == LockMode::EXCLUSIVE) {
            return true;
        }

        // 行级锁只允许 S -> X。
        if (own_it->lock_mode_ != LockMode::SHARED) {
            throw InternalError("Unexpected record lock mode");
        }

        // S -> X 原地升级
        own_it->lock_mode_ = LockMode::EXCLUSIVE;
    } else {
        // 新增行级 X 请求
        queue.request_queue_.emplace_back(
            txn_id, LockMode::EXCLUSIVE
        );
        queue.request_queue_.back().granted_ = true;
    }

    queue.group_lock_mode_ = GroupLockMode::X;
    txn->lock_set().insert(lock_data_id);

    return true;
    
}

/**
 * @description: 申请表级读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_shared_on_table(Transaction* txn, int tab_fd) {
    std::scoped_lock guard{latch_};

    // 1. 参数及事务状态检查
    if (txn == nullptr) {
        throw InternalError("Invalid transaction");
    }

    const auto txn_id = txn->get_transaction_id();

    if (txn->get_state() == TransactionState::SHRINKING) {
        throw TransactionAbortException(
            txn_id, AbortReason::LOCK_ON_SHIRINKING
        );
    }

    if (txn->get_state() != TransactionState::GROWING) {
        throw InternalError("Transaction is not in GROWING state");
    }

    // 2. 获取表级锁请求队列
    LockDataId lock_data_id(tab_fd, LockDataType::TABLE);
    auto& queue = lock_table_[lock_data_id];

    // 3. 查找当前事务已经持有的锁
    auto own_it = std::find_if(
        queue.request_queue_.begin(),
        queue.request_queue_.end(),
        [&](const LockRequest& req) {
            return req.txn_id_ == txn_id && req.granted_;
        }
    );

    // 4. 确定目标锁模式
    LockMode target_mode = LockMode::SHARED;

    if (own_it != queue.request_queue_.end()) {
        switch (own_it->lock_mode_) {
            case LockMode::SHARED:
            case LockMode::S_IX:
            case LockMode::EXCLUSIVE:
                // 已有锁足以满足 S 的要求
                return true;

            case LockMode::INTENTION_EXCLUSIVE:
                // IX + S = SIX
                target_mode = LockMode::S_IX;
                break;

            case LockMode::INTENTION_SHARED:
                // IS -> S
                target_mode = LockMode::SHARED;
                break;
        }
    }

    // 5. 检查其他事务的已授予锁
    for (const auto& req : queue.request_queue_) {
        if (!req.granted_ || req.txn_id_ == txn_id) {
            continue;
        }

        bool compatible = false;

        if (target_mode == LockMode::SHARED) {
            // S 与其他事务的 IS、S 兼容
            compatible =
                req.lock_mode_ == LockMode::INTENTION_SHARED ||
                req.lock_mode_ == LockMode::SHARED;
        } else {
            // SIX 只与其他事务的 IS 兼容
            compatible =
                req.lock_mode_ == LockMode::INTENTION_SHARED;
        }

        if (!compatible) {
            throw TransactionAbortException(
                txn_id, AbortReason::DEADLOCK_PREVENTION
            );
        }
    }

    // 6. 通过兼容性检查，新增或升级 LockRequest
    if (own_it != queue.request_queue_.end()) {
        // 升级已有锁，不重复添加请求
        own_it->lock_mode_ = target_mode;
    } else {
        // 新申请
        queue.request_queue_.emplace_back(txn_id, target_mode);
        queue.request_queue_.back().granted_ = true;
    }

    // 7. 更新 GroupLockMode
    // 前面已验证：目标 S 只能与 IS/S 共存；
    // 目标 SIX 只能与 IS 共存。
    queue.group_lock_mode_ =
        (target_mode == LockMode::S_IX)
            ? GroupLockMode::SIX
            : GroupLockMode::S;

    // 8. 同步维护事务持锁集合
    txn->lock_set().insert(lock_data_id);

    return true;
}

/**
 * @description: 申请表级写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_exclusive_on_table(Transaction* txn, int tab_fd) {
    // 1. 参数与事务状态检查
    if (txn == nullptr) {
        throw InternalError("Invalid transaction");
    }

    std::scoped_lock guard{latch_};
    
    const auto txn_id = txn->get_transaction_id();

    if (txn->get_state() == TransactionState::SHRINKING) {
        throw TransactionAbortException(
            txn_id, AbortReason::LOCK_ON_SHIRINKING
        );
    }

    if (txn->get_state() != TransactionState::GROWING) {
        throw InternalError("Transaction is not in GROWING state");
    }

    // 2. 获取表级锁请求队列
    LockDataId lock_data_id(tab_fd, LockDataType::TABLE);
    auto& queue = lock_table_[lock_data_id];

    // 3. 检查当前事务是否已经持有 X 锁
    auto own_it = std::find_if(
        queue.request_queue_.begin(),
        queue.request_queue_.end(),
        [&](const LockRequest& req) {
            return req.txn_id_ == txn_id && req.granted_;
        }
    );

    if (own_it != queue.request_queue_.end()
        && own_it->lock_mode_ == LockMode::EXCLUSIVE) {
        // 重复申请，直接成功
        return true;
    }

    // 4. 检查是否存在其他事务持有任何锁
    // X 与其他事务的 IS、IX、S、SIX、X 均不兼容
    for (const auto& req : queue.request_queue_) {
        if (!req.granted_ || req.txn_id_ == txn_id) {
            continue;
        }

        // No-Wait：立即终止申请事务
        throw TransactionAbortException(
            txn_id, AbortReason::DEADLOCK_PREVENTION
        );
    }

    // 5. 新增或升级当前事务的锁
    if (own_it != queue.request_queue_.end()) {
        // IS / IX / S / SIX -> X
        // 升级已有请求，不重复插入
        own_it->lock_mode_ = LockMode::EXCLUSIVE;
    } else {
        // 当前事务没有持有该表的锁
        queue.request_queue_.emplace_back(
            txn_id, LockMode::EXCLUSIVE
        );
        queue.request_queue_.back().granted_ = true;
    }

    // 6. 更新整体锁模式
    queue.group_lock_mode_ = GroupLockMode::X;

    // 7. 同步维护事务的持锁集合
    txn->lock_set().insert(lock_data_id);

    return true;
}

/**
 * @description: 申请表级意向读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */

bool LockManager::lock_IS_on_table(Transaction* txn, int tab_fd) {
    std::scoped_lock guard(latch_);

    if (txn == nullptr) {
        throw InternalError("invalid transaction pointer");
    }

    if (txn->get_state() == TransactionState::SHRINKING) {
        throw TransactionAbortException(
            txn->get_transaction_id(),
            // ????
            AbortReason::LOCK_ON_SHIRINKING
        );
    }

    // 已经提交或终止的事务不能继续申请锁。
    // 当前约定由 TransactionManager::begin() 初始化 GROWING。
    if (txn->get_state() != TransactionState::GROWING) {
        throw InternalError("transaction is not in GROWING state");
    }

    /* review 代码结论:
       1. LockID 参考 txn_defs.h
       2. RequestQueue
       3.
    */

    auto lock_data_id = LockDataId(tab_fd, LockDataType::TABLE);

    // 这个锁已经被申请了?
    // IS 的兼容对象: IS IX S SIX , 但是不兼容 X

    //====================================
    // 1. 检查当前事务是不是有锁. 如果当前事务拿的是 X 锁, 就可以进一步处理;
    // 2. 如果当前事务没有锁, group_mode 是 X, 那就可以 Abort 了;
    // 3. group_mode 不是 X, 那就可以操作, 并且 group_mode 保持原状, IS 是最低一档.
    // 还是在分析的时候用变量记录一下吧.
    //====================================

    // 注意 lock_table_ 是从 LockDataId -> LockRequestQueue
    // 所以应该可以从这里直接获取一个 Queue 然后直接检查
    // std::list<LockRequest> request_queue_;

    // 如果 Key 不存在, operator[] 会直接默认构造一个空队列。
    auto& lock_queue_of_current_tab = lock_table_[lock_data_id];

    // 处理这段逻辑:
    // 1. 是不是当前事务在要求锁; 可以申请更低的锁, 面对同一种锁只进行一次分配.
    // 2. 如果不是, 那么如果已经有 X 了, 就要拒绝

    for (const auto& request : lock_queue_of_current_tab.request_queue_) {
        if (request.txn_id_ == txn->get_transaction_id()
            && request.granted_) {

            // 试图重复申请 IS
            // 给分配一下, 不用检查过多?
            //
            // 修正: 当前事务已经持有任意表级锁模式,
            // 都足以满足 IS 的要求, 不需要重复分配。
            return true;

        } else {
            // 持有锁的, 并非当前事务
            // 看看是否持有 X 做出阻碍.
            // 如果有 X, 无法获得这个锁, 甚至需要回滚.
            // 不对, 这种情况已经通过上面的 group_mode 检查过了?
            // 所以剩下的只有可能是 IS IX S SIX
            // 上面处理了相同, ...
            // 循环是不是也可以免去, 直接利用 fd lock_data_id 来定位相同的 request?

            // 或者这部分直接不需要了, 能不能加留给下面利用了 LockGroup 的逻辑?
            //
            // 修正: 这里不需要逐个检查其他事务的锁模式。
            // 当前事务的重复申请检查结束后, 再使用 GroupLockMode 判断兼容性。
        }
    }

    // 已经排除了当前事务自己持有 X 的情况。
    // 因此如果 Group == X, 说明其他事务持有冲突锁。
    if (lock_queue_of_current_tab.group_lock_mode_ == GroupLockMode::X) {
        throw TransactionAbortException(
            txn->get_transaction_id(),
            AbortReason::DEADLOCK_PREVENTION
        );
    }

    // lock_table_[lock_data_id] = std::move(LockRequestQueue());
    // 不需要手动创建和移动队列, 前面 operator[] 已经处理。

    auto lock_request = LockRequest(
        txn->get_transaction_id(),
        LockMode::INTENTION_SHARED
    );

    lock_request.granted_ = true;
    lock_queue_of_current_tab.request_queue_.push_back(lock_request);

    auto origin_group_mode = lock_queue_of_current_tab.group_lock_mode_;

    // NON_LOCK 应当是初始化的时候对应的状态?
    // 是的, 队列默认初始化为 NON_LOCK。
    // 新增 IS 只会让 NON_LOCK 变成 IS, 其他兼容模式保持不变。
    lock_queue_of_current_tab.group_lock_mode_ =
        (origin_group_mode == GroupLockMode::NON_LOCK)
            ? GroupLockMode::IS
            : origin_group_mode;

    // !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!
    txn->lock_set().insert(lock_data_id);

    // 因为此时尚没有对这个加锁, 所以可以直接以当前的锁为 group_mode
    // 修正: 只有原 Group == NON_LOCK 才能直接设为 IS。
    // 如果原来是 IX / S / SIX, 必须保留原 Group。

    return true;
}


/**
 * @description: 申请表级意向写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_IX_on_table(Transaction* txn, int tab_fd) { 
    std::scoped_lock guard{latch_};

    if (txn == nullptr) {
        throw InternalError("Invalid transaction");
    }

    if (txn->get_state() == TransactionState::SHRINKING) {
        throw TransactionAbortException(
            txn->get_transaction_id(),
            AbortReason::LOCK_ON_SHIRINKING
        );
    }

    if (txn->get_state() != TransactionState::GROWING) {
        throw InternalError("Transaction is not in GROWING state");
    }

    auto lock_data_id = LockDataId(tab_fd, LockDataType::TABLE);
    auto& current_lock_queue = lock_table_[lock_data_id];

    bool should_goto_six = false;
    bool other_txn_holds_shared = false;
    bool update_from_IS_to_IX = false;
    // bool current_txn_holds_shared = false; This can be tracked with 
    // `should_goto_six`
    // LockRequest& current_txn_request = current_lock_queue.request_queue_.begin();

    for (const auto& request : current_lock_queue.request_queue_) {
        if (request.txn_id_ == txn->get_transaction_id()
            && request.granted_) {
            // 更加高级，直接成功。
            // 因为这些高级锁的存在，也不用担心其他方面持有了一些更为高级的锁。
            if (request.lock_mode_ == LockMode::INTENTION_EXCLUSIVE
                || request.lock_mode_ == LockMode::S_IX
                || request.lock_mode_ == LockMode::EXCLUSIVE) {
                return true;
            } else if (request.lock_mode_ == LockMode::INTENTION_SHARED) {
                // 从 IS 升级为 IX, 但是要避开 S SIX X(有 IS, 不存在)
                // 方法: group 不应为 S SIX 
                if (current_lock_queue.group_lock_mode_ == GroupLockMode::S
                    || current_lock_queue.group_lock_mode_ == GroupLockMode::SIX) {
                    throw TransactionAbortException(
                        txn->get_transaction_id(),
                        AbortReason::DEADLOCK_PREVENTION
                    );
                }
                update_from_IS_to_IX = true;
                // 等待后续分配 IX
            } else if (request.lock_mode_ == LockMode::SHARED) {
                // 升级为 SIX, IX SIX X 都不可能, 要考虑 S, 不能有其他 S
                // 怎么判断不能有其他 S? GROUP Mode 做得到吗? 做不到.
                should_goto_six = true;
            } else {
                // GroupMode::NON_LOCK
            }
        } else if (request.lock_mode_ == LockMode::SHARED
                   && request.granted_
                   && request.txn_id_ != txn->get_transaction_id()) {
            other_txn_holds_shared = true;
        }
    } // 排除当前事务自身持有锁的情况. 但是升级也需要有所考虑

    // 整体有 S, 但是当前没有 S. 那就必然有其他的有 S. 需要 Abort
    if ((current_lock_queue.group_lock_mode_ == GroupLockMode::S 
            && !should_goto_six)
        || current_lock_queue.group_lock_mode_ == GroupLockMode::SIX
        || current_lock_queue.group_lock_mode_ == GroupLockMode::X) {
        throw TransactionAbortException(
            txn->get_transaction_id(),
            AbortReason::DEADLOCK_PREVENTION
        );
    }

    LockMode final_target_mode = LockMode::INTENTION_EXCLUSIVE;

    // 其他的也有 S.
    if (other_txn_holds_shared && should_goto_six) {
        throw TransactionAbortException(
            txn->get_transaction_id(),
            AbortReason::DEADLOCK_PREVENTION
        );
    } else if (!other_txn_holds_shared && should_goto_six) {
        // 其他的没有 S 而自己有, 直接升格成为 SIX
        final_target_mode = LockMode::S_IX;
    }


    
    if (should_goto_six) {
        // S -> SIX
        // 后续的性能优化点: 把这个纳入上面遍历流程里面.
        auto current_S_lock_request = std::find_if(current_lock_queue.request_queue_.begin(),
                  current_lock_queue.request_queue_.end(),
                  [&](const LockRequest& req) {
                    return req.txn_id_ == txn->get_transaction_id()
                           && req.lock_mode_ == LockMode::SHARED
                           && req.granted_;
                  });
        if (current_S_lock_request == current_lock_queue.request_queue_.end()) {
            throw InternalError("S lock request not found");
        }
        current_S_lock_request->lock_mode_ = LockMode::S_IX;
    } else if (update_from_IS_to_IX) {
        // IS -> IX
        auto current_IS_lock_request = 
            std::find_if(current_lock_queue.request_queue_.begin(),
                  current_lock_queue.request_queue_.end(),
                  [&](const LockRequest& req) {
                    return req.txn_id_ == txn->get_transaction_id()
                    && req.lock_mode_ == LockMode::INTENTION_SHARED
                    && req.granted_;
                  });
        if (current_IS_lock_request == current_lock_queue.request_queue_.end()) {
            throw InternalError("S lock request not found");
        }
        current_IS_lock_request->lock_mode_ = LockMode::INTENTION_EXCLUSIVE;
    } else {
        auto lock_request = LockRequest(
            txn->get_transaction_id(), 
            final_target_mode
        );

        lock_request.granted_ = true;
        
        current_lock_queue.request_queue_.push_back(lock_request);
    }



    auto origin_group_mode = current_lock_queue.group_lock_mode_;

    decltype(origin_group_mode) new_group_mode = GroupLockMode::IX;

    if (origin_group_mode == GroupLockMode::NON_LOCK
        || origin_group_mode == GroupLockMode::IS
        || origin_group_mode == GroupLockMode::S) {
        new_group_mode = (should_goto_six)? 
            GroupLockMode::SIX: GroupLockMode::IX;
    }

    current_lock_queue.group_lock_mode_ = new_group_mode;
    txn->lock_set().insert(lock_data_id);

    return true;
    
}

/**
 * @description: 释放锁
 * @return {bool} 返回解锁是否成功
 * @param {Transaction*} txn 要释放锁的事务对象指针
 * @param {LockDataId} lock_data_id 要释放的锁ID
 */
bool LockManager::unlock(Transaction* txn, LockDataId lock_data_id) { 
    if (txn == nullptr) {
        throw InternalError("Invalid transaction");
    }

    std::scoped_lock guard{latch_};
    const auto txn_id = txn->get_transaction_id();

    // 1. 查找指定数据对象的锁请求队列
    auto table_it = lock_table_.find(lock_data_id);
    if (table_it == lock_table_.end()) {
        return false;
    }

    auto& queue = table_it->second;
    auto& requests = queue.request_queue_;

    // 2. 确认当前事务确实持有该对象的锁
    auto request_it = std::find_if(
        requests.begin(),
        requests.end(),
        [&](const LockRequest& req) {
            return req.txn_id_ == txn_id && req.granted_;
        }
    );

    if (request_it == requests.end()) {
        return false;
    }

    // 检查事务锁集合与全局锁表的一致性
    if (txn->lock_set().find(lock_data_id) ==
        txn->lock_set().end()) {
        throw InternalError("Inconsistent transaction lock set");
    }

    // 3. 移除当前事务的锁请求
    requests.erase(request_it);

    // 4. 根据剩余请求重新计算 GroupLockMode
    if (requests.empty()) {
        // 没有剩余请求，直接删除这个锁对象
        lock_table_.erase(table_it);
    } else {
        bool has_is = false;
        bool has_ix = false;
        bool has_s = false;
        bool has_six = false;
        bool has_x = false;

        for (const auto& req : requests) {
            if (!req.granted_) {
                continue;
            }

            switch (req.lock_mode_) {
                case LockMode::INTENTION_SHARED:
                    has_is = true;
                    break;
                case LockMode::INTENTION_EXCLUSIVE:
                    has_ix = true;
                    break;
                case LockMode::SHARED:
                    has_s = true;
                    break;
                case LockMode::S_IX:
                    has_six = true;
                    break;
                case LockMode::EXCLUSIVE:
                    has_x = true;
                    break;
            }
        }

        if (has_x) {
            queue.group_lock_mode_ = GroupLockMode::X;
        } else if (has_six || (has_s && has_ix)) {
            queue.group_lock_mode_ = GroupLockMode::SIX;
        } else if (has_s) {
            queue.group_lock_mode_ = GroupLockMode::S;
        } else if (has_ix) {
            queue.group_lock_mode_ = GroupLockMode::IX;
        } else if (has_is) {
            queue.group_lock_mode_ = GroupLockMode::IS;
        } else {
            queue.group_lock_mode_ = GroupLockMode::NON_LOCK;
        }
    }

    // 5. 更新事务持有的锁集合
    txn->lock_set().erase(lock_data_id);

    // 6. 第一次成功解锁后，事务进入收缩阶段
    if (txn->get_state() == TransactionState::GROWING) {
        txn->set_state(TransactionState::SHRINKING);
    }

    // No-Wait 模式下不存在需要唤醒的等待事务
    return true;
}