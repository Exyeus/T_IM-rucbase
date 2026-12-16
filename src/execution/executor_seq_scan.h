// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/config.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "record/rm_defs.h"
#include "record/rm_file_handle.h"
#include "system/sm_manager.h"
#include "system/sm_meta.h"
#include <cstring>
#include <string_view>
#include "record/rm_scan.h"

class SeqScanExecutor : public AbstractExecutor {
private:
    std::string tab_name_;              // 表的名称
    std::vector<Condition> conds_;      // scan的条件
    RmFileHandle* fh_;                  // 表的数据文件句柄
    std::vector<ColMeta> cols_;         // scan后生成的记录的字段
    size_t len_;                        // scan后生成的每条记录的长度
    std::vector<Condition> fed_conds_;  // 同conds_，两个字段相同(???

    Rid rid_{.page_no = INVALID_PAGE_ID, .slot_no = -1};
    std::unique_ptr<RecScan> scan_;  // table_iterator

    SmManager* sm_manager_;
    void find_next_match() {
        while (!scan_->is_end()) {
            // 获取当前物理记录的位置
            rid_ = scan_->rid();

            // 没有 WHERE 条件，直接返回
            if (fed_conds_.empty()) {
                return;
            }

            // 读取记录，检查谓词
            auto rec = fh_->get_record(rid_, context_);

            if (matches(*rec)) {
                return;
            }

            // 不满足条件，继续扫描
            scan_->next();
        }

        // 扫描结束，重置 rid
        rid_ = Rid{.page_no = INVALID_PAGE_ID, .slot_no = -1};
    }

    bool matches(const RmRecord& rec) const {
        for (const auto& cond : fed_conds_) {
            // 获取左操作数
            const auto& lhs = *get_col(cols_, cond.lhs_col);
            const char* lhs_data = rec.data + lhs.offset;

            const char* rhs_data;
            int rhs_len;
            ColType rhs_type;

            // WHERE age >= 20
            if (cond.is_rhs_val) {
                const auto& val = cond.rhs_val;

                if (!val.raw) {
                    throw InternalError("Uninitialized condition value");
                }

                rhs_data = val.raw->data;
                rhs_len = val.raw->size;
                rhs_type = val.type;
            } else {
                // WHERE score > average_score
                const auto& rhs = *get_col(cols_, cond.rhs_col);

                rhs_data = rec.data + rhs.offset;
                rhs_len = rhs.len;
                rhs_type = rhs.type;
            }

            if (lhs.type != rhs_type) {
                throw IncompatibleTypeError(
                    coltype2str(lhs.type),
                    coltype2str(rhs_type)
                );
            }

            // 任意一个条件不满足，直接淘汰
            if (!compare_fields(
                    lhs_data, rhs_data,
                    lhs.type, lhs.len, rhs_len,
                    cond.op)) {
                return false;
            }
        }

        return true;
    }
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

public:
    SeqScanExecutor(SmManager* sm_manager, std::string tab_name, std::vector<Condition> conds, Context* context) {
        sm_manager_ = sm_manager;
        tab_name_ = std::move(tab_name);
        conds_ = std::move(conds);
        TabMeta& tab = sm_manager_->db_.get_table(tab_name_);
        fh_ = sm_manager_->fhs_.at(tab_name_).get();
        cols_ = tab.cols;
        len_ = cols_.back().offset + cols_.back().len;

        context_ = context;

        fed_conds_ = conds_;
    }

    /**
     * @brief 构建表迭代器scan_,
     * 并开始迭代扫描,直到扫描到第一个满足谓词条件的元组停止,
     * 并赋值给rid_
     *
     */
    void begin_tuple() override { 
        scan_ = std::make_unique<RmScan>(fh_);
        find_next_match();
    }

    /**
     * @brief 从当前scan_指向的记录开始迭代扫描,直到扫描到第一个满足谓词条件的元组停止,并赋值给rid_
     *
     */
    void next_tuple() override {    
        if (is_end()) {
            return;
        }

        // 跳过已经消费的记录
        scan_->next();

        // 寻找下一条匹配记录
        find_next_match();
    }

    /**
     * @brief 返回下一个满足扫描条件的记录
     *
     * @return std::unique_ptr<RmRecord>
     */
    std::unique_ptr<RmRecord> next() override { 
        if (is_end()) {
            return nullptr;
        }

        // 获取当前记录，不移动游标
        return fh_->get_record(rid_, context_);
    }

    bool is_end() const override {
        return !scan_ || scan_->is_end();
    }

    size_t tuple_len() const override { 
        return len_;
    }

    const std::vector<ColMeta>& cols() const override { 
        return cols_;
    }

    ColMeta get_col_offset(const TabCol& target) override {
        return *get_col(cols_, target);
    }

    Rid& rid() override { 
        return rid_; 
    }
};
