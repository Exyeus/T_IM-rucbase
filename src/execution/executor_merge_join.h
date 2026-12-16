// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstddef>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "record/rm_defs.h"
#include "system/sm_meta.h"
#include <cstring>
#include <string_view>
#include "index/b_plus_tree.h"

/**
 * @brief 排序归并连接（Sort-Merge Join）。
 *
 * 左右孩子的输出都已按各自的连接键升序排列（Planner 会在两侧放置 SortExecutor）。
 * 算子同时推进左右两侧，只输出连接键相等、且满足其余连接条件的记录对。
 * 输出记录的布局与嵌套循环连接相同：左孩子记录在前，右孩子记录在后。
 *
 * @note 两侧都可能出现连接键重复的记录。火山模型的孩子算子只能向前迭代，不能回退。
 */
class MergeJoinExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> left_;   // 左孩子，按 left_key_ 升序输出
    std::unique_ptr<AbstractExecutor> right_;  // 右孩子，按 right_key_ 升序输出
    size_t len_;                               // 连接后每条记录的长度
    std::vector<ColMeta> cols_;                // 连接后记录的字段；右孩子字段的 offset 已加上左记录长度

    Condition merge_cond_;                   // 归并键：left_key_ = right_key_
    ColMeta left_key_;                       // 连接键在左孩子记录中的位置
    ColMeta right_key_;                      // 连接键在右孩子记录中的位置
    std::vector<Condition> residual_conds_;  // 其余连接条件，在连接键相等后继续检查
    // 请自行添加归并过程所需的状态。

    // 缓存当前连接键相等的两组记录
    std::vector<std::unique_ptr<RmRecord>> left_group_;
    std::vector<std::unique_ptr<RmRecord>> right_group_;

    // 组内笛卡尔积的两个游标
    size_t left_idx_ = 0;
    size_t right_idx_ = 0;

    // 整个归并连接是否结束
    bool is_end_ = false;
    int compare_keys(const RmRecord& lhs,
                 const ColMeta& lhs_col,
                 const RmRecord& rhs,
                 const ColMeta& rhs_col) const {
        const char* a = lhs.data + lhs_col.offset;
        const char* b = rhs.data + rhs_col.offset;

        if (lhs_col.type != rhs_col.type) {
            throw IncompatibleTypeError(
                coltype2str(lhs_col.type),
                coltype2str(rhs_col.type)
            );
        }

        // 两侧字符串字段的声明长度可能不同
        if (lhs_col.type == TYPE_STRING) {
            std::string_view sa(a, lhs_col.len);
            std::string_view sb(b, rhs_col.len);

            sa = sa.substr(0, sa.find('\0'));
            sb = sb.substr(0, sb.find('\0'));

            return sa.compare(sb);
        }

        // INT 和 FLOAT 复用已有的比较函数
        return compare_index_key(
            a, b, lhs_col.type, lhs_col.len
        );
    }

    bool load_next_group() {
        // 1. 清空上一组记录
        left_group_.clear();
        right_group_.clear();

        left_idx_ = 0;
        right_idx_ = 0;

        // 2. 双指针寻找相同的连接键
        while (!left_->is_end() && !right_->is_end()) {
            auto left_rec = left_->next();
            auto right_rec = right_->next();

            int cmp = compare_keys(
                *left_rec, left_key_,
                *right_rec, right_key_
            );

            // 左侧较小，左侧前进
            if (cmp < 0) {
                left_->next_tuple();
                continue;
            }

            // 右侧较小，右侧前进
            if (cmp > 0) {
                right_->next_tuple();
                continue;
            }

            // 3. 找到相同的连接键，保存第一对记录
            left_group_.push_back(std::move(left_rec));
            right_group_.push_back(std::move(right_rec));

            left_->next_tuple();
            right_->next_tuple();

            // 4. 收集左侧剩余的同键记录
            while (!left_->is_end()) {
                auto rec = left_->next();

                if (compare_keys(
                        *rec, left_key_,
                        *left_group_.front(), left_key_
                    ) != 0) {
                    break;
                }

                left_group_.push_back(std::move(rec));
                left_->next_tuple();
            }

            // 5. 收集右侧剩余的同键记录
            while (!right_->is_end()) {
                auto rec = right_->next();

                if (compare_keys(
                        *rec, right_key_,
                        *right_group_.front(), right_key_
                    ) != 0) {
                    break;
                }

                right_group_.push_back(std::move(rec));
                right_->next_tuple();
            }

            // 成功收集一对同键分组
            return true;
        }

        // 至少一侧已经耗尽，无法形成新的匹配
        return false;
    }

    bool matches_residual() {
        // 没有附加条件，直接通过
        if (residual_conds_.empty()) {
            return true;
        }

        // 获取当前组合拼接后的记录
        auto rec = next();

        for (const auto& cond : residual_conds_) {
            const auto& lhs = *get_col(cols_, cond.lhs_col);

            int cmp;

            // 右操作数是常量
            if (cond.is_rhs_val) {
                const auto& val = cond.rhs_val;

                if (!val.raw) {
                    throw InternalError("Uninitialized condition value");
                }

                ColMeta rhs;
                rhs.type = val.type;
                rhs.len = val.raw->size;
                rhs.offset = 0;

                cmp = compare_keys(
                    *rec, lhs,
                    *val.raw, rhs
                );
            } else {
                // 右操作数是另一个字段
                const auto& rhs = *get_col(cols_, cond.rhs_col);

                cmp = compare_keys(
                    *rec, lhs,
                    *rec, rhs
                );
            }

            // 判断比较结果是否满足对应运算符
            switch (cond.op) {
                case OP_EQ:
                    if (cmp != 0) return false;
                    break;

                case OP_NE:
                    if (cmp == 0) return false;
                    break;

                case OP_LT:
                    if (cmp >= 0) return false;
                    break;

                case OP_GT:
                    if (cmp <= 0) return false;
                    break;

                case OP_LE:
                    if (cmp > 0) return false;
                    break;

                case OP_GE:
                    if (cmp < 0) return false;
                    break;

                default:
                    throw InternalError("Invalid comparison operator");
            }
        }

        return true;
    }
    void advance_pair() {
        // 内层循环前进
        ++right_idx_;

        // 右侧遍历完毕
        if (right_idx_ >= right_group_.size()) {
            right_idx_ = 0;
            ++left_idx_;
        }
    }

    void find_next_match() {
        while (true) {
            // 1. 当前分组还有未检查的组合
            while (left_idx_ < left_group_.size()) {

                // 检查剩余的连接条件
                if (matches_residual()) {
                    return;
                }

                // 当前组合不满足条件，继续前进
                advance_pair();
            }

            // 2. 当前分组已经耗尽，寻找下一组
            if (!load_next_group()) {
                is_end_ = true;
                return;
            }
        }
    }

public:
    /**
     * @param conds conds[0] 为归并键（列与列的 OP_EQ，lhs 来自左孩子、rhs 来自右孩子），其余为附加条件。
     * @throws InternalError conds 为空或 conds[0] 不是列与列的等值条件。
     */
    MergeJoinExecutor(std::unique_ptr<AbstractExecutor> left,
                      std::unique_ptr<AbstractExecutor> right,
                      std::vector<Condition> conds) {
        if (conds.empty() || conds.front().is_rhs_val || conds.front().op != OP_EQ) {
            throw InternalError("MergeJoinExecutor requires a column equality as its first condition");
        }
        left_ = std::move(left);
        right_ = std::move(right);
        len_ = left_->tuple_len() + right_->tuple_len();
        cols_ = left_->cols();
        auto right_cols = right_->cols();
        for (auto& col : right_cols) {
            col.offset += static_cast<int>(left_->tuple_len());
        }
        cols_.insert(cols_.end(), right_cols.begin(), right_cols.end());

        merge_cond_ = conds.front();
        left_key_ = *get_col(left_->cols(), merge_cond_.lhs_col);
        right_key_ = *get_col(right_->cols(), merge_cond_.rhs_col);
        residual_conds_.assign(std::make_move_iterator(conds.begin() + 1), std::make_move_iterator(conds.end()));
    }

    void begin_tuple() override { 
        left_->begin_tuple();
        right_->begin_tuple();
        
        // 清空分组缓存
        left_group_.clear();
        right_group_.clear();

        // 初始化组内游标
        left_idx_ = 0;
        right_idx_ = 0;

        is_end_ = false;

        // 定位第一条有效连接结果
        find_next_match();
    }

    void next_tuple() override { 
        if (is_end_) {
            return;
        }

        // 当前组合已经消费完毕
        advance_pair();

        // 寻找下一组满足所有条件的记录对
        find_next_match();
    }

    std::unique_ptr<RmRecord> next() override { 
        if (is_end_) {
            return nullptr;
        }
        const auto& left_rec = left_group_[left_idx_];
        const auto& right_rec = right_group_[right_idx_];

        auto rec = std::make_unique<RmRecord>(len_);

        std::memcpy(rec->data, left_rec->data, left_->tuple_len());
        std::memcpy(rec->data + left_->tuple_len(), right_rec->data, right_->tuple_len());

        return rec;
    }


    bool is_end() const override {
        return is_end_;
    }

    size_t tuple_len() const override {
        return len_;
    }

    const std::vector<ColMeta>& cols() const override {
        return cols_;
    }
    Rid& rid() override { return abstract_rid_; }
};
