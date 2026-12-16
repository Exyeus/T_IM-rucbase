// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "record/rm_defs.h"
#include "system/sm_meta.h"
#include <algorithm>
#include "index/b_plus_tree.h"

/**
 * @brief 按单个字段对子算子的输出排序。
 *
 * 用于 ORDER BY，也作为排序归并连接两侧的输入。输出记录的字段布局与子算子完全相同。
 * 框架只支持单个排序键；如需多键排序，可自行扩展数据结构。
 */
class SortExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> prev_;  // 子算子
    ColMeta sort_col_;                        // 排序字段在子算子输出记录中的位置和类型
    bool is_desc_;                            // 是否降序
    // 提示：排序算子需要先读完子算子的全部输出，再按顺序返回。
    // 请自行添加保存记录和迭代位置所需的成员。
    // 保存子算子输出的所有记录
    std::vector<std::unique_ptr<RmRecord>> records_;

    // 当前访问的记录下标
    size_t cursor_ = 0;

public:
    SortExecutor(std::unique_ptr<AbstractExecutor> prev, const TabCol& sel_cols, bool is_desc) {
        prev_ = std::move(prev);
        sort_col_ = *get_col(prev_->cols(), sel_cols);
        is_desc_ = is_desc;
    }

    void begin_tuple() override {
        // 1. 清空之前的状态
        records_.clear();
        cursor_ = 0;

        // 2. 收集子算子的全部记录
        for (prev_->begin_tuple();
            !prev_->is_end();
            prev_->next_tuple()) {

            records_.push_back(prev_->next());
        }

        // 3. 根据指定字段进行排序
        std::sort(records_.begin(), records_.end(),
                [this](const auto& a, const auto& b) {
            // 获取排序字段的起始地址
            const char* lhs = a->data + sort_col_.offset;
            const char* rhs = b->data + sort_col_.offset;

            // 复用 B+ Tree 中已有的字段比较函数
            int cmp = compare_index_key(
                lhs,
                rhs,
                sort_col_.type,
                sort_col_.len
            );

            // 降序或升序
            return is_desc_ ? cmp > 0 : cmp < 0;
        });
    }

    void next_tuple() override {
        if (!is_end()) {
            ++cursor_;
        }
    }

    std::unique_ptr<RmRecord> next() override {
        if (is_end()) {
            return nullptr;
        }

        return std::make_unique<RmRecord>(*records_[cursor_]);
    }

    bool is_end() const override {
        return cursor_ >= records_.size();
    }

    size_t tuple_len() const override {
        return prev_->tuple_len();
    }

    const std::vector<ColMeta>& cols() const override {
        return prev_->cols();
    }
    Rid& rid() override { return abstract_rid_; }
};
