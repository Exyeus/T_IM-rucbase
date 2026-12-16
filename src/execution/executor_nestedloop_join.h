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
#include <cstring>
#include <string_view>

class NestedLoopJoinExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> left_;   // 左儿子节点（需要join的表）
    std::unique_ptr<AbstractExecutor> right_;  // 右儿子节点（需要join的表）
    size_t len_;                               // join后获得的每条记录的长度
    std::vector<ColMeta> cols_;                // join后获得的记录的字段

    std::vector<Condition> fed_conds_;  // join条件
    bool is_end_;

    bool compare_fields(const char* lhs,
                    const char* rhs,
                    ColType type,
                    int lhs_len,
                    int rhs_len,
                    CompOp op) const {
        // 统一处理六种比较运算
        auto compare = [op](const auto& a, const auto& b) {
            switch (op) {
                case OP_EQ: return a == b;
                case OP_NE: return a != b;
                case OP_LT: return a < b;
                case OP_GT: return a > b;
                case OP_LE: return a <= b;
                case OP_GE: return a >= b;
                default:
                    throw InternalError("Invalid comparison operator");
            }
        };

        switch (type) {
            case TYPE_INT: {
                int a, b;

                std::memcpy(&a, lhs, sizeof(int));
                std::memcpy(&b, rhs, sizeof(int));

                return compare(a, b);
            }

            case TYPE_FLOAT: {
                float a, b;

                std::memcpy(&a, lhs, sizeof(float));
                std::memcpy(&b, rhs, sizeof(float));

                return compare(a, b);
            }

            case TYPE_STRING: {
                std::string_view a(lhs, lhs_len);
                std::string_view b(rhs, rhs_len);

                // 去除定长字符串末尾的零填充
                a = a.substr(0, a.find('\0'));
                b = b.substr(0, b.find('\0'));

                return compare(a, b);
            }

            default:
                throw InternalError("Invalid column type");
        }
    }

    bool matches() {
        // 没有连接条件，直接做笛卡尔积
        if (fed_conds_.empty()) {
            return true;
        }

        // 获取拼接后的完整记录
        auto rec = next();

        for (const auto& cond : fed_conds_) {
            // 获取左操作数的元数据及数据地址
            const auto& lhs = *get_col(cols_, cond.lhs_col);
            const char* lhs_data = rec->data + lhs.offset;

            const char* rhs_data;
            int rhs_len;
            ColType rhs_type;

            // 右操作数可能是常量，也可能是另一个字段
            if (cond.is_rhs_val) {
                const auto& val = cond.rhs_val;

                if (!val.raw) {
                    throw InternalError("Uninitialized condition value");
                }

                rhs_data = val.raw->data;
                rhs_len = val.raw->size;
                rhs_type = val.type;
            } else {
                const auto& rhs = *get_col(cols_, cond.rhs_col);

                rhs_data = rec->data + rhs.offset;
                rhs_len = rhs.len;
                rhs_type = rhs.type;
            }

            // 检查类型是否一致
            if (lhs.type != rhs_type) {
                throw IncompatibleTypeError(
                    coltype2str(lhs.type),
                    coltype2str(rhs_type)
                );
            }

            // 比较两个字段
            if (!compare_fields(
                    lhs_data, rhs_data,
                    lhs.type, lhs.len, rhs_len,
                    cond.op)) {
                return false;
            }
        }

        return true;
    }

    void find_next_match() {
        // 外层循环遍历左表
        while (!left_->is_end()) {

            // 内层循环遍历右表
            while (!right_->is_end()) {

                // 找到匹配的组合，暂停遍历
                if (matches()) {
                    return;
                }

                right_->next_tuple();
            }

            // 右表已经遍历完毕，左表前进一次
            left_->next_tuple();

            // 重置右表游标
            if (!left_->is_end()) {
                right_->begin_tuple();
            }
        }

        // 所有组合均已检查
        is_end_ = true;
    }

public:
    NestedLoopJoinExecutor(std::unique_ptr<AbstractExecutor> left,
                           std::unique_ptr<AbstractExecutor> right,
                           std::vector<Condition> conds) {
        left_ = std::move(left);
        right_ = std::move(right);
        // 这波属于是 schema 已经做好了
        len_ = left_->tuple_len() + right_->tuple_len();
        cols_ = left_->cols();
        auto right_cols = right_->cols();
        for (auto& col : right_cols) {
            col.offset += static_cast<int>(left_->tuple_len());
        }

        cols_.insert(cols_.end(), right_cols.begin(), right_cols.end());
        is_end_ = false;
        fed_conds_ = std::move(conds);
    }

    void begin_tuple() override { 
        left_->begin_tuple();
        right_->begin_tuple();

        if (left_->is_end() || right_->is_end()) {
            is_end_ = true;
            return;
        }

        is_end_ = false;
        find_next_match();
    }

    void next_tuple() override { 
        if (is_end_) {
            return;
        }
        right_->next_tuple();
        find_next_match();
    }

    std::unique_ptr<RmRecord> next() override { 
        // 获取左右子算子当前指向的记录
        auto left_rec = left_->next();
        auto right_rec = right_->next();

        // 为 Join 结果分配空间
        auto rec = std::make_unique<RmRecord>(len_);

        // 拷贝左侧记录
        std::memcpy(
            rec->data,
            left_rec->data,
            left_->tuple_len()
        );

        // 拷贝右侧记录
        std::memcpy(
            rec->data + left_->tuple_len(),
            right_rec->data,
            right_->tuple_len()
        );

        return rec;
    }

    size_t tuple_len() const override {
        return len_;
    }

    const std::vector<ColMeta>& cols() const override {
        return cols_;
    }

    bool is_end() const override {
        return is_end_;
    }

    Rid& rid() override { 
        return abstract_rid_; 
    }

};
