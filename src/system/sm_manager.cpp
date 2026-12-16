// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "sm_manager.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <ranges>
#include <sstream>
#include <system_error>
#include <utility>

#include "common/context.h"
#include "common/wire_result.h"
#include "index/index_manager.h"
#include "record/rm_manager.h"
#include "storage/buffer_pool_manager.h"
#include "storage/disk_manager.h"
#include "record/rm_scan.h"

namespace {

namespace fs = std::filesystem;

/**
 * @brief 将数据库名约束为当前目录下的单个路径分量。
 * @throws RMDBError 名称为空、包含父目录或包含路径分隔符。
 */
fs::path database_path(const std::string& db_name) {
    fs::path path(db_name);
    if (path.empty() || path != path.filename() || path == "." || path == "..") {
        throw RMDBError("Invalid database name: " + db_name);
    }
    return path;
}

/**
 * @brief 序列化后再覆盖元数据文件，避免序列化失败时提前清空旧文件。
 * @throws InternalError 序列化、打开或写入失败。
 */
void write_meta_file(const fs::path& path, const DbMeta& db) {
    std::ostringstream serialized;
    serialized << db;
    if (!serialized) {
        throw InternalError("cannot serialize database metadata");
    }

    std::ofstream output(path, std::ios::out | std::ios::trunc);
    if (!output) {
        throw InternalError("cannot open database metadata: " + path.string());
    }
    output << serialized.str();
    output.flush();
    if (!output) {
        throw InternalError("cannot write database metadata: " + path.string());
    }
}

/**
 * @brief 将系统命令的字符串结果转换成统一的 WireResultSet。
 * @throws InternalError 上下文为空、行列不匹配或结果超过教学版缓存上限。
 */
void set_string_result(Context* context,
                       std::vector<std::string> column_names,
                       std::vector<std::vector<std::string>> row_values) {
    if (context == nullptr) {
        throw InternalError("utility result requires a request context");
    }

    std::vector<WireResultColumn> columns;
    columns.reserve(column_names.size());
    for (auto& name : column_names) {
        columns.push_back({.name = std::move(name), .type = TYPE_STRING});
    }
    context->result().set_columns(std::move(columns));

    for (auto& values : row_values) {
        std::vector<WireResultCell> row;
        row.reserve(values.size());
        for (auto& value : values) {
            row.push_back({.type = TYPE_STRING, .str_val = std::move(value)});
        }
        context->result().add_row(std::move(row));
    }
}

}  // namespace

bool SmManager::is_dir(const std::string& db_name) const { return fs::is_directory(database_path(db_name)); }

void SmManager::create_db(const std::string& db_name) const {
    const fs::path db_path = database_path(db_name);
    if (fs::exists(db_path)) {
        throw DatabaseExistsError(db_name);
    }

    if (!fs::create_directory(db_path)) {
        throw DatabaseExistsError(db_name);
    }

    try {
        DbMeta new_db;
        new_db.name_ = db_name;
        write_meta_file(db_path / DB_META_NAME, new_db);
        disk_manager_->create_file((db_path / LOG_FILE_NAME).string());
    } catch (...) {
        // 只回滚本次刚创建的目录，不触碰任何既有路径。
        std::error_code ignored;
        fs::remove_all(db_path, ignored);
        throw;
    }
}

void SmManager::drop_db(const std::string& db_name) {
    const fs::path db_path = database_path(db_name);
    if (!fs::is_directory(db_path) || !fs::is_regular_file(db_path / DB_META_NAME)) {
        throw DatabaseNotFoundError(db_name);
    }
    if (db_.name_ == db_name) {
        throw InternalError("cannot drop an open database: " + db_name);
    }
    if (fs::remove_all(db_path) == 0) {
        throw DatabaseNotFoundError(db_name);
    }
}

/**
 * // TODO(Lab 3): 加载数据库元数据，并打开所有表文件和索引文件。
 */
void SmManager::open_db(const std::string& db_name) {
    const fs::path db_path = database_path(db_name);

    if (!fs::is_directory(db_path) || !fs::is_regular_file(db_path / DB_META_NAME)) {
        throw DatabaseNotFoundError(db_name);
    }

    auto old_path = fs::current_path();
    fs::current_path(db_path);

    DbMeta next_db;
    // 把 fhs_ 的类型推导出来, 用于定义 next_fhs
    decltype(fhs_) next_fhs;
    decltype(indexes_) next_indexes;

    try {
        std::ifstream input(DB_META_NAME);

        if (!(input >> next_db)) {
            throw InternalError("cannot read database metadata");
        }

        for (const auto& [tab_name, tab] : next_db.tabs_) {
            // 底层 : open() -> fd
            next_fhs[tab_name] = rm_manager_->open_file(tab_name);

            for (const auto& index : tab.indexes) {
                auto index_name = index_manager_->make_index_name(tab_name, index.cols);
                next_indexes[index_name] = index_manager_->open_index(tab_name, index.cols);
            }
        }

    } catch (...) {
        // 没成功, 就把打开过的通通关掉
        for (auto& [name, ih] : next_indexes) {
            if (ih) {
                index_manager_->close_index(ih.get());
            }
        }

        for (auto& [name, fh] : next_fhs) {
            if (fh) {
                rm_manager_->close_file(fh.get());
            }
        }

        fs::current_path(old_path);
        throw;
    }

    db_ = std::move(next_db);
    fhs_ = std::move(next_fhs);
    indexes_ = std::move(next_indexes);
}

void SmManager::flush_meta() const { write_meta_file(DB_META_NAME, db_); }

void SmManager::show_database(Context* context) const { set_string_result(context, {"Database"}, {{db_.name_}}); }

/**
 * // TODO(Lab 3): 刷盘并关闭所有表、索引和数据库元数据。
 */
void SmManager::close_db() {
    flush_meta();

    for (auto& [name, ih] : indexes_) {
        index_manager_->close_index(ih.get());
    }
    // fhs_.clear() 负责销毁容器中的 unique_ptr，进而释放 RmFileHandle 对象占用的内存。
    indexes_.clear();

    for (auto& [name, fh] : fhs_) {
        rm_manager_->close_file(fh.get());
    }
    fhs_.clear();

    // 构造一个空的 DbMeta 对象，赋值给 db_，从而清空原有的数据库名称、表定义、索引定义等信息。
    db_ = DbMeta{};

    // interesting
    fs::current_path("..");
}

void SmManager::show_tables(Context* context) {
    std::vector<std::vector<std::string>> rows;
    rows.reserve(db_.tabs_.size());
    // C++20：`map | std::views::values` 只遍历 value（表元数据），不关心 key。
    // 等价于 for (const auto& [name, tab] : db_.tabs_) { ... 使用 tab ... }
    for (const auto& tab : db_.tabs_ | std::views::values) {
        rows.push_back({tab.name});
    }
    set_string_result(context, {"Tables"}, std::move(rows));
}

void SmManager::desc_table(const std::string& tab_name, Context* context) {
    const TabMeta& tab = db_.get_table(tab_name);

    std::vector<std::vector<std::string>> rows;
    rows.reserve(tab.cols.size());
    for (const auto& col : tab.cols) {
        rows.push_back({col.name, coltype2str(col.type), col.index ? "YES" : "NO"});
    }
    set_string_result(context, {"Field", "Type", "Index"}, std::move(rows));
}

void SmManager::create_table(const std::string& tab_name, const std::vector<ColDef>& col_defs, Context* context) {
    // 逻辑上的表是否存在
    if (db_.is_table(tab_name)) {
        throw TableExistsError(tab_name);
    }
    // C++20：unordered_map::contains，避免 find/end 比较。
    // 运行时的文件句柄是否存在
    if (fhs_.contains(tab_name)) {
        throw InternalError("Record handle already exists: " + tab_name);
    }
    if (col_defs.empty()) {
        throw InvalidRecordSizeError(0);
    }

    std::vector<std::string> col_names;
    col_names.reserve(col_defs.size());
    int record_size = 0;
    // C++17 结构化绑定：ColDef 是聚合类型，可拆成 name/type/len。
    // 等价于 for (const auto& col_def : col_defs) { 使用 col_def.name 等 }
    for (const auto& [name, type, len] : col_defs) {
        // C++20 ranges::find：直接对容器查找，无需 begin()/end()。
        if (std::ranges::find(col_names, name) != col_names.end()) {
            throw ColumnExistsError(name);
        }
        col_names.push_back(name);

        const bool fixed_length_mismatch = (type == TYPE_INT && len != static_cast<int>(sizeof(int))) ||
                                           (type == TYPE_FLOAT && len != static_cast<int>(sizeof(float)));
        if (len <= 0 || fixed_length_mismatch) {
            throw InvalidColLengthError(len);
        }
        if (len > RM_MAX_RECORD_SIZE) {
            throw InvalidRecordSizeError(len);
        }
        const int next_record_size = record_size + len;
        if (next_record_size > RM_MAX_RECORD_SIZE) {
            throw InvalidRecordSizeError(next_record_size);
        }
        record_size = next_record_size;
    }
    // 这就是 SCHEMA 啊
    // 字段按声明顺序连续存放，offset 是字段在一条记录中的起始位置。
    int curr_offset = 0;
    TabMeta tab;
    tab.name = tab_name;
    tab.cols.reserve(col_defs.size());
    // 同上：结构化绑定展开 ColDef 的三个成员。
    for (const auto& [name, type, len] : col_defs) {
        ColMeta col;
        col.tab_name = tab_name;
        col.name = name;
        col.type = type;
        col.len = len;
        col.offset = curr_offset;
        curr_offset += len;
        tab.cols.push_back(std::move(col));
    }

    // 先构造候选目录，只有文件句柄和 db.meta 都准备成功后才替换当前目录。
    DbMeta next_db = db_;
    next_db.tabs_[tab_name] = tab;
    rm_manager_->create_file(tab_name, record_size);

    try {
        fhs_.emplace(tab_name, rm_manager_->open_file(tab_name));
        write_meta_file(DB_META_NAME, next_db);
        db_ = std::move(next_db);
    } catch (...) {
        // 只清理本次建表产生的句柄和文件，再保留原目录供调用者继续使用。
        if (auto handle = fhs_.find(tab_name); handle != fhs_.end()) {
            rm_manager_->close_file(handle->second.get());
            fhs_.erase(handle);
        }
        rm_manager_->destroy_file(tab_name);
        throw;
    }
}

void SmManager::drop_table(const std::string& tab_name, Context* context) {
    // TODO(Lab 3): 删除表的索引、记录文件、句柄和元数据。
    const auto& tab = db_.get_table(tab_name);

    // file handles
    auto fh = fhs_.find(tab_name);
    if (fh == fhs_.end()) {
        throw InternalError("Record handle not found:" + tab_name);
    }
    // std::vector<IndexMeta> TabMeta::indexes
    for (const auto& index : tab.indexes) {
        auto index_name = index_manager_->make_index_name(tab_name, index.cols);
        // indexes_ 是当前 SmManager 里面的变量? 这体现了 Index 和 tab 之间怎样的关系?
        auto it = indexes_.find(index_name);

        if (it == indexes_.end()) {
            throw InternalError("Index handle not found:" + index_name);
        }

        index_manager_->close_index(it->second.get());
        indexes_.erase(it);

        index_manager_->destroy_index(tab_name, index.cols);
    }

    rm_manager_->close_file(fh->second.get());
    fhs_.erase(fh);

    rm_manager_->destroy_file(tab_name);
    db_.tabs_.erase(tab_name);

    flush_meta();
}
/**
 * 在 tab_name 里面, 把 cols_name 里面选中的列, 搞出来构建索引.
 * unique 作为一个布尔值, 用于规定是否为唯一索引.
 * context 包括: log, lock, transaction. 先不管怎么用的.
 */
void SmManager::create_index(const std::string& tab_name,
                             const std::vector<std::string>& col_names,
                             bool unique,
                             Context* context) {
    // TODO(Lab 3): 用 IndexMeta::make(表, 列, unique) 构造定义，再交给 IndexManager::create_index。
    // 表中已有的记录也要插入新索引。若声明了 UNIQUE 而已有数据存在重复 key，
    // 建索引应失败：清理已创建的索引文件和句柄，不修改元数据，再把异常抛给上层。
    const auto& tab = db_.get_table(tab_name);

    // 这个 tab 的这个 column 已经建立了 index
    if (tab.is_index(col_names)) {
        // 细节 names, 因为可能有复合索引
        throw IndexExistsError(tab_name, col_names);
    }

    std::vector<ColMeta> cols;

    for (const auto& name : col_names) {
        if (std::any_of(cols.begin(), cols.end(), [&](const ColMeta& col) {
            return col.name == name;
        })) {
            throw ColumnExistsError(name);
        }
        cols.push_back(*tab.get_col(name));
    }

    // 在这一步, 索引得以创建? 不过应该只是元数据/逻辑上的声明吧.
    auto index = IndexMeta::make(tab_name, cols, unique);
    // 这个 make_index_name 给我一种把 tab name & cols -> hash value 的感觉.
    auto index_name = index_manager_->make_index_name(tab_name, cols);

    if (indexes_.contains(index_name) || index_manager_->exists(tab_name, cols)) {
        throw IndexExistsError(tab_name, col_names);
    }
    // at(key) -> value?
    auto* fh = fhs_.at(tab_name).get();

    DbMeta next_db = db_;
    auto& next_tab = next_db.get_table(tab_name);

    next_tab.indexes.push_back(index);
    for (const auto& name : col_names) {
        next_tab.get_col(name)->index = true;
    }
    // 注意这一步,  **物理** 上的创建.
    index_manager_->create_index(index);
    try {
        auto& ih = indexes_[index_name];
        // table + cols -> unique index. 不过真实情况下会不会不止一个, 多搞几种索引以应对对于一个热点的不同访问
        ih = index_manager_->open_index(tab_name, cols);

        for (RmScan scan(fh); !scan.is_end(); scan.next()) {
            Rid rid = scan.rid();
            auto rec = fh->get_record(rid, context);

            auto key = index.make_key(rec->data);
            // 这里应该是在物理上正式确立完备的索引. 不过, 这里每一步都 insert 一下是不是太影响性能了?
            ih->insert_entry(key.data(), rid, context? context->transaction(): nullptr);
        }
        // 新的数据库元数据此时用上了.
        write_meta_file(DB_META_NAME, next_db);
        db_ = std::move(next_db);
    } catch (...) {
        // 出问题了, 就把这个 index 按照名字删除.
        auto it = indexes_.find(index_name);
        if (it != indexes_.end()) {
            if (it->second) {
                index_manager_->close_index(it->second.get());
            }
            indexes_.erase(it);
        }

        index_manager_->destroy_index(tab_name, cols);
        throw;
    }
}

/**
 * // TODO(Lab 3): 关闭并删除索引，同时维护索引元数据。
 * 这里关闭/删除的范围是什么?
 */
void SmManager::drop_index(const std::string& tab_name, const std::vector<std::string>& col_names, Context* context) {
    
    const auto& tab = db_.get_table(tab_name);
    auto index = *tab.get_index_meta(col_names);

    auto index_name = index_manager_->make_index_name(tab_name, col_names);

    auto it = indexes_.find(index_name);

    if (it == indexes_.end()) {
        throw InternalError("Index handle not found: " + index_name);
    }

    // 新的 DB 元数据, 目标是删掉 tab_name & col_name 下面的索引
    DbMeta next_db = db_;
    auto& next_tab = next_db.get_table(tab_name);

    next_tab.indexes.erase(next_tab.get_index_meta(col_names));

    // 这时是把这个 table 相关的 cols 的 index 全都不参加了?
    // 我以为会是 col_names 里面的 cols?
    /*
    理论上确实只需要重新判断 col_names 涉及的字段。
    但需要理解，ColMeta::index 是一个派生属性（Derived Attribute），
    其值完全可以通过 TabMeta::indexes 推导出来。
    这可能会是一个后续的性能优化点, 不要全部重置再恢复.
    */
    for (auto& col : next_tab.cols) {
        col.index = false;
    }

    for (const auto& remaining_index : next_tab.indexes) {
        for (const auto& col : remaining_index.cols) {
            next_tab.get_col(col.name)->index = true;
        }
    }

    index_manager_->close_index(it->second.get());
    indexes_.erase(it);

    // index_manager_->destroy_index(tab_name, col_names);
    // auto index = *tab.get_index_meta(col_names);
    // index 这个元信息, 函数调用完了应该也就回收了.
    index_manager_->destroy_index(tab_name, index.cols);

    write_meta_file(DB_META_NAME, next_db);
    db_ = std::move(next_db);
}

/**
 * // TODO(Lab 3): 与按字段名删除索引的重载共享核心逻辑。
 */
void SmManager::drop_index(const std::string& tab_name, const std::vector<ColMeta>& cols, Context* context) {
    std::vector<std::string> col_names;
    col_names.reserve(cols.size());

    for (const auto& col : cols) {
        col_names.push_back(col.name);
    }

    drop_index(tab_name, col_names, context);
}
