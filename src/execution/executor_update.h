// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "record/rm_defs.h"
#include "record/rm_file_handle.h"
#include "system/sm_manager.h"
#include "system/sm_meta.h"
#include "transaction/transaction.h"
#include "transaction/concurrency/lock_manager.h"

/**
 * Update 可以理解为旧索引项的删除、新索引项的插入，以及原地更新 Record。
 * 假设执行：
    UPDATE student SET age = 21 WHERE id = 1001;

    那么刚才的三个索引会发生什么变化？
    索引	            Old Key	        New Key	操作
    INDEX(id)	        1001	        1001	跳过
    INDEX(age)	        20	            21	    删除旧项，插入新项
    INDEX(age, score)	(20, 95)	   (21, 95)	删除旧项，插入新项

    Rid 始终保持不变。
 */
class UpdateExecutor : public AbstractExecutor {
private:
    TabMeta tab_;
    std::vector<Condition> conds_;
    RmFileHandle* fh_;
    std::vector<Rid> rids_;
    std::string tab_name_;
    std::vector<SetClause> set_clauses_;
    SmManager* sm_manager_;

public:
    UpdateExecutor(SmManager* sm_manager,
                   const std::string& tab_name,
                   std::vector<SetClause> set_clauses,
                   std::vector<Condition> conds,
                   std::vector<Rid> rids,
                   Context* context) {
        sm_manager_ = sm_manager;
        tab_name_ = tab_name;
        set_clauses_ = std::move(set_clauses);
        tab_ = sm_manager_->db_.get_table(tab_name);
        fh_ = sm_manager_->fhs_.at(tab_name).get();
        conds_ = std::move(conds);
        rids_ = std::move(rids);
        context_ = context;
    }
    /**
     * @brief 按 rids_ 逐条更新记录，并维护表上的全部索引。
     * @throws DuplicateKeyError 新值与某个唯一索引中已有的 key 冲突。抛出前，发生冲突的这一行
     *         （记录本身以及它在所有索引中的项）必须恢复原状。
     * @note 把一行的唯一键更新为它原来的值不算冲突。
     */
    std::unique_ptr<RmRecord> next() override { 
        auto* txn = context_? context_->transaction(): nullptr;

        struct IndexChange {
            BPlusTree* ih;
            std::vector<char> old_key;
            std::vector<char> new_key;
        };

        for (const auto& rid : rids_) {
            if (context_ != nullptr && context_->transaction() != nullptr) {
                if (context_->lock_manager() == nullptr) {
                    throw InternalError("Missing lock manager");
                }

                context_->lock_manager()->lock_exclusive_on_record(
                    context_->transaction(), rid, fh_->fd()
                );
            }
            auto old_rec = fh_->get_record(rid, context_);
            RmRecord new_rec(*old_rec);

            /*
            例如 SET age = 21, score = 99.5 会对应两个 SetClause：
            lhs	        rhs
            age	        21
            score	    99.5
            
            */
            for (auto& clause : set_clauses_) {
                // 这句的现实意义
                const auto& col = *tab_.get_col(clause.lhs.col_name);
                auto& val = clause.rhs;

                if (col.type != val.type) {
                    throw IncompatibleTypeError(coltype2str(col.type), coltype2str(val.type));
                }

                if (val.raw == nullptr) {
                    val.init_raw(col.len);
                } else if (val.raw->size != col.len) {
                    throw InternalError("Update value size mismatch");
                }

                std::memcpy(new_rec.data + col.offset, val.raw->data, col.len);
            }
            
            // changes 最核心的作用是推迟实际修改，保证多个索引之间的一致性。
            std::vector<IndexChange> changes;

            for (const auto& index : tab_.indexes) {
                auto old_key = index.make_key(old_rec->data);
                auto new_key = index.make_key(new_rec.data);

                if (old_key == new_key) {
                    continue;
                }

                auto index_name = sm_manager_->get_index_manager()->make_index_name(
                    tab_name_, index.cols
                );

                auto* ih = sm_manager_->indexes_.at(index_name).get();

                // 如果必须是唯一索引
                if (index.unique) {
                    std::vector<Rid> results;
                    ih->get_value(new_key.data(), &results, txn);

                    for (const auto& existing_rid : results) {
                        // 不等, 说明 1 key -> n records
                        if (existing_rid != rid) {
                            throw DuplicateKeyError();
                        }
                    }
                }

                // 记录真正的改动
                // 如果 old_key == new_key, 不会得到记录;
                // 
                changes.push_back({ih, std::move(old_key), std::move(new_key)});
            }
            // 在实际修改数据之前记录 Before Image，供事务 Abort 使用。
            // 此时已完成列值校验及唯一索引冲突检查。
            if (txn != nullptr) {
                txn->append_write_record(
                    WriteRecord(
                        WType::UPDATE_TUPLE,
                        tab_name_,
                        rid,
                        *old_rec
                    )
                );
            }
            // 正式更新
            // 如果此时申请行级 X 锁失败，可能已经修改了索引，导致表与索引不一致。
            // 所以在正式接通并发控制时，我们还需要确保：
            // 在读取旧记录和修改任何索引之前，就取得目标记录的 X 锁。
            // 此外，基础版 abort() 只恢复表记录，不会自动恢复索引变化；
            // 索引事务一致性属于后续需要补齐的路径。
            for (auto& change : changes) {
                change.ih->delete_entry(change.old_key.data(), rid, txn);
                change.ih->insert_entry(change.new_key.data(), rid, txn);
            }

            fh_->update_record(rid, new_rec.data, context_);
        }
        return nullptr;
    }

    Rid& rid() override { return abstract_rid_; }
};
