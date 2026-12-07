// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "b_plus_tree.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <limits>
#include <memory>

#include "common/errors.h"
#include "index_scan.h"
#include "storage/buffer_pool_manager.h"
#include "storage/disk_manager.h"
#include "storage/page.h"

/*
索引最基本的意义：把根据某个字段查找记录的问题，转化为根据 key 快速找到 RID 的问题。
B+ 树采用另一种组织方式：把有序目录分散存放到多个结点（Node）中，再用一棵树管理这些结点。
B+ 树索引最重要的基本概念之一：索引负责定位记录，Record Manager 负责存储和读取记录。
假设我们要查找 key = 40，先从根结点 P2 判断应该进入哪棵子树，然后读取相应的叶子结点，从中获得 RID。
内部结点负责确定下一步访问的子树，叶子结点才负责检查目标 key 是否存在。此外，如果我们要插入 key=5，也需要先到达 P3，再插入并更新相应的导航 key。
*/


/**
 * @brief left < right -> -1;
 *  left > right -> 1; 
 *  left = right -> 0
 */
int compare_index_key(const char* left, const char* right, ColType type, int column_length) {
    // 任意是 nullptr 就 GG
    if (left == nullptr || right == nullptr || column_length <= 0) {
        throw InternalError("Invalid index comparison input");
    }
    switch (type) {
        case TYPE_INT: {
            if (column_length != static_cast<int>(sizeof(int))) {
                throw InternalError("Invalid integer index key length");
            }
            int left_value;
            int right_value;

            // 可能因为本质 binary file, 所以必须将字节予以 interpret?
            // 为什么不用 static_cast 之类的?
            memcpy(&left_value, left, sizeof(left_value));
            memcpy(&right_value, right, sizeof(right_value));
            // l > r -> -1; l > r -> 1; else -> 0
            return (left_value < right_value) ? -1 : ((left_value > right_value) ? 1 : 0);
        }
        case TYPE_FLOAT: {
            if (column_length != static_cast<int>(sizeof(float))) {
                throw InternalError("Invalid float index key length");
            }
            float left_value;
            float right_value;
            memcpy(&left_value, left, sizeof(left_value));
            memcpy(&right_value, right, sizeof(right_value));
            return (left_value < right_value) ? -1 : ((left_value > right_value) ? 1 : 0);
        }
        case TYPE_STRING:

            // 字典序比较
            return memcmp(left, right, column_length);
        default:
            throw InternalError("Unexpected data type");
    }
}

/**
 * @brief l < r -> -1; l > r -> 1; l = r -> 0
 */
int compare_index_key(const char* left,
                      const char* right,
                      const std::vector<ColType>& column_types,
                      const std::vector<int>& column_lengths) {
    if (column_types.size() != column_lengths.size()) {
        throw InternalError("Invalid composite index metadata");
    }
    int offset = 0;
    for (size_t i = 0; i < column_types.size(); ++i) {
        int result = compare_index_key(left + offset, right + offset, column_types[i], column_lengths[i]);
        if (result != 0) return result;
        offset += column_lengths[i];
    }
    return 0;
}

BPlusTreeNode::BPlusTreeNode(const IndexFileHeader* file_header, Page* page) : file_header_(file_header), page_(page) {
    page_header_ = reinterpret_cast<IndexPageHeader*>(page_->get_data());
    keys_ = page_->get_data() + sizeof(IndexPageHeader);
    rids_ = reinterpret_cast<Rid*>(keys_ + file_header_->keys_region_size_);
}

page_id_t BPlusTreeNode::get_page_no() const noexcept { return page_->get_page_id().page_no; }

PageId BPlusTreeNode::get_page_id() const noexcept { return page_->get_page_id(); }

page_id_t BPlusTreeNode::remove_and_return_only_child() {
    assert(get_size() == 1);
    page_id_t child_page_no = value_at(0);
    erase_pair(0);
    assert(get_size() == 0);
    return child_page_no;
}

int BPlusTreeNode::find_child(const BPlusTreeNode* child) const {
    int child_index = 0;
    while (child_index < page_header_->key_count && get_rid(child_index)->page_no != child->get_page_no()) {
        ++child_index;
    }
    assert(child_index < page_header_->key_count);
    return child_index;
}

/**
 * @brief 在当前node中查找第一个>=target的key_idx
 *
 * @return key_idx，范围为[0,num_key)，如果返回的key_idx=num_key，则表示target大于最后一个key
 * @note 返回key index（同时也是rid index），作为slot no
 */
int BPlusTreeNode::lower_bound(const char* target) const {
    // todo-lab5:
    // 查找当前节点中第一个大于等于target的key，并返回key的位置给上层
    // 提示: 可以采用多种查找方式，如顺序遍历、二分查找等；使用compare_index_key()函数进行比较
    /*
    for (int i = 0; i < get_size(); ++i) {
        int cmp = compare_index_key(
            get_key(i),
            target,
            file_header_->column_types_,
            file_header_->column_lengths_
        );

        if (cmp >= 0) {
            return i;
        }
    }

    return get_size();*/

    int left = 0;
    int right = get_size();

    while (left != right) {
        int mid = left + (right - left) / 2;
        int cmp = compare_index_key(
            get_key(mid),
            target,
            file_header_->column_types_,
            file_header_->column_lengths_
        );

        if (cmp < 0) {
            // goto right part
            left = mid + 1;
            // 这部分的重要性: 1. 范围必须有效缩减; 2. mid 确实没用
        } else {
            // complicated part: for getting the first one
            // cannot just end here
            right = mid;
        }
    }

    return left;
}

/**
 * @brief 在当前node中查找第一个>target的key_idx
 *
 * @return key_idx，范围为[0,num_key]，如果返回的key_idx=num_key，
 *         则表示target大于等于最后一个key
 * @note 内部结点用它定位孩子时，返回 0 表示 target 比第一个 key 还小
 *        （只会出现在最左侧路径上）。
 */
int BPlusTreeNode::upper_bound(const char* target) const {
    // todo-lab5:
    // 查找当前节点中第一个大于target的key，并返回key的位置给上层
    // 提示: 可以采用多种查找方式：顺序遍历、二分查找等；使用compare_index_key()函数进行比较
    int left = 0;
    int right = get_size();
    /*
    cmp < 0：key[mid] < target
    cmp == 0：key[mid] == target
    cmp > 0：key[mid] > target
    */
    while (left < right) {
        int mid = left + (right - left) / 2;

        int cmp = compare_index_key(
            get_key(mid),
            target,
            file_header_->column_types_,
            file_header_->column_lengths_
        );

        if (cmp <= 0) {
            // mid: <= target
            left = mid + 1;
        } else {
            right = mid;
        }
    }

    return left;
}

/**
 * @brief 用于叶子结点根据key来查找该结点中的键值对
 * 值value作为传出参数，函数返回是否查找成功
 *
 * @param key 目标key
 * @param[out] value 传出参数，目标key对应的Rid.
 * 其实现方式是: *value = get_rid(pos);
 * @return 目标key是否存在
 */
bool BPlusTreeNode::leaf_lookup(const char* key, Rid** value) {
    // todo-lab5:
    // 1. 在叶子节点中获取目标key所在位置
    // 2. 判断目标key是否存在
    // 3. 如果存在，获取key对应的Rid，并赋值给传出参数value
    // 提示：可以调用lower_bound()和get_rid()函数。

    int pos = lower_bound(key);

    if (pos < get_size() &&
        compare_index_key(
            get_key(pos),
            key,
            file_header_->column_types_,
            file_header_->column_lengths_
        ) == 0) {
        
        *value = get_rid(pos);

        return true;
    }
    return false;
}

/**
 * 用于内部结点（非叶子节点）查找目标key所在的孩子结点（子树）
 * @param key 目标key
 * @return page_id_t 目标key所在的孩子节点（子树）的存储页面编号
 */
page_id_t BPlusTreeNode::internal_lookup(const char* key) {
    // todo-lab5:
    // 1. 查找当前非叶子节点中目标key所在孩子节点（子树）的位置；key 比第一个 key 还小时进入第一个孩子
    // 2. 获取该孩子节点（子树）所在页面的编号
    // 3. 返回页面编号

    /*
    target	upper_bound	child_idx	孩子
    5	    0	        0	        P3
    30	    2	        1	        P4
    40	    2	        1	        P4
    60	    3	        2	        P5
    */
    int pos = upper_bound(key);
    int child_idx = (pos == 0)? pos: pos - 1;

    return value_at(child_idx);
}

/**
 * @brief 在指定位置插入n个连续的键值对
 * 将key的前n位插入到原来keys中的pos位置；将rid的前n位插入到原来rids中的pos位置
 *
 * @param pos 要插入键值对的位置
 * @param key 连续键数组的起始地址。
 * @param rid 连续 Rid 数组的起始地址。
 * @param n 键值对数量
 * @note [0,pos)           [pos,num_key)
 *                            key_slot
 *                            /      \
 *                           /        \
 *       [0,pos)     [pos,pos+n)   [pos+n,num_key+n)
 *                      key           key_slot
 */
void BPlusTreeNode::insert_pairs(int pos, const char* key, const Rid* rid, int n) {
    // todo-lab5:
    // 1. 判断pos的合法性
    // 2. 通过key获取n个连续键值对的key值，并把n个key值插入到pos位置
    // 3. 通过rid获取n个连续键值对的rid值，并把n个rid值插入到pos位置
    // 4. 更新当前节点的键数量
    int old_size = get_size();

    // pos, n, size valid?
    if (pos < 0 || pos > old_size || n < 0 || n > get_max_size() - old_size) {
        throw InternalError("Pos or size invalid");
    }
    if (n == 0) {
        return;
    }
    if (key == nullptr || rid == nullptr) {
        throw InternalError("null insert_pairs input");
    }

    int key_len = file_header_->key_length_;
    int should_move_cnt = old_size - pos;

    std::memmove(get_key(pos + n),
                 get_key(pos),
                 should_move_cnt * key_len);
    std::memmove(get_rid(pos + n),
                 get_rid(pos),
                 should_move_cnt * sizeof(Rid));
    std::memcpy(get_key(pos),
                key,
                n * key_len);
    std::memcpy(get_rid(pos),
                rid,
                n * sizeof(Rid));

    /* std::memmove(keys_ + pos * file_header_->key_length_,
                 keys_ + (pos + n) * file_header_->key_length_,
                 n * file_header_->key_length_);
    // rid 数组不是 bytes, 所以不用去指定 length
    std::memmove(rids_+ pos,
                 rids_ + pos + n,
                 n * sizeof(rid)); */
    set_size(old_size + n);

    
}

/**
 * @brief 用于在结点中插入单个键值对。
 * 函数返回插入后的键值对数量
 *
 * @param key 要插入的键。
 * @param value 要插入的 Rid。
 * @return int 键值对数量
 */
int BPlusTreeNode::insert(const char* key, const Rid& value) {
    // todo-lab5:
    // 1. 查找要插入的键值对应该插入到当前节点的哪个位置
    // 2. 插入键值对并保持有序；相同 key 可以并存（插在已有相同 key 的后面）
    // 3. 返回完成插入操作之后的键值对数量

    if (key == nullptr) {
        throw InternalError("invalid key");
    }
    /*
    int current_size = get_size();
    // 是否需要给 size==0 单独来一个 corner case？
    if (current_size == 0) {

    }

    for (int i = 0; i < current_size; ++i) {
        int cmp = compare_index_key(
            get_key(i),
            key,
            file_header_->column_types_,
            file_header_->column_lengths_
        );
        // 是啊，因为 key 的类型不一样，所以应当引入后面这两个标准
        if (cmp < 0) {
            // element at i <= this ready-to-insert key
            // 不取等, 因为上面说了, 是插在后面
            insert_pairs(i, key, &value, 1);
        }
    }*/
    int pos = upper_bound(key);
    // 这个函数属实好用啊.
    insert_pairs(pos, key, &value, 1);
    return get_size();
}

/**
 * @brief 用于在结点中的指定位置删除单个键值对
 *
 * @param pos 要删除键值对的位置
 */
void BPlusTreeNode::erase_pair(int pos) {
    // todo-lab5:
    // 1. 删除该位置的key
    // 2. 删除该位置的rid
    // 3. 更新结点的键值对数量

    int curr_size = get_size();
    // 注意是等于, 不像插入那样留一个给分裂, 这里没有就是没有
    if (pos < 0 || pos >= curr_size) {
        throw InternalError("invalid position for erasing");
    }
    int should_move_cnt = curr_size - pos - 1;
    // 一个问题是, 如果 pos 是最后一个, 这个 pointer 可以移动覆盖吗?
    // 也许逻辑删除就够了.
    std::memmove(get_key(pos), 
                 get_key(pos + 1), 
                 should_move_cnt * file_header_->key_length_
                );
    std::memmove(get_rid(pos),
                 get_rid(pos + 1),
                 should_move_cnt * sizeof(Rid));
    // 本来用的 curr_size-- 属于是糖了
    set_size(curr_size - 1);
}

/**
 * @brief 用于在结点中删除指定key的键值对。函数返回删除后的键值对数量
 *
 * @param key 要删除的键值对key值
 * @return 完成删除操作后的键值对数量
 */
int BPlusTreeNode::remove(const char* key, const Rid& rid) {
    // todo-lab5:
    // 1. 查找 (key, rid) 所在的位置；同一 key 可能有多条，要同时匹配 rid
    // 2. 如果存在则删除该键值对
    // 3. 返回完成删除操作后的键值对数量

    if (key == nullptr) {
        throw InternalError("invalid key");
    }
    int candidate_pos = lower_bound(key);
    int candidate_ceil = upper_bound(key);

    for (int pos = candidate_pos; pos < candidate_ceil; pos++) {
        // 可能有多个吗? 如果有的话, 或许可以合并为一批来作为性能优化.
        if (*get_rid(pos) == rid) {
            erase_pair(pos);
            // size - 1 已经由 erase 来做了.
            break;
        }
    }

    return get_size();

}

BPlusTree::BPlusTree(DiskManager* disk_manager, BufferPoolManager* buffer_pool_manager, int file_descriptor)
    : disk_manager_(disk_manager),
      buffer_pool_manager_(buffer_pool_manager),
      file_descriptor_(file_descriptor),
      file_header_() {
    alignas(int) char buf[PAGE_SIZE]{};
    disk_manager_->read_page(file_descriptor_, INDEX_FILE_HEADER_PAGE, buf, PAGE_SIZE);
    auto file_header = std::make_unique<IndexFileHeader>();
    file_header->deserialize(buf);

    // page_count_ is not a physical high-water mark after deletion or a crash.
    // Never reuse a page that is already present in the file.
    int64_t file_size = disk_manager_->get_file_size(file_descriptor_);
    if (file_size < 0) {
        throw InternalError("BPlusTree: cannot stat index file");
    }
    int64_t physical_pages_64 = file_size / PAGE_SIZE + (file_size % PAGE_SIZE != 0);
    if (physical_pages_64 > std::numeric_limits<page_id_t>::max()) {
        throw InternalError("BPlusTree: index file is too large");
    }
    auto physical_pages = static_cast<page_id_t>(physical_pages_64);
    disk_manager_->set_fd2pageno(file_descriptor_, std::max(file_header->page_count_, physical_pages));
    file_header_ = std::move(file_header);
}

/**
 * @brief 用于查找指定键所在的叶子结点
 * @param key 要查找的目标key值
 * @param operation 查找到目标键值对后要进行的操作类型, 包括 { Find, Insert, Delete }
 * @param transaction 事务参数，如果不需要则默认传入nullptr
 * @param find_first 是否从叶子链表的最左端开始查找. 這個後續会比较有用, 用于删除的时候找准
 * @return 目标叶子结点（IndexNode 离开作用域即 unpin）以及根结点是否加锁
 */
std::pair<IndexNode, bool> BPlusTree::find_leaf_page(const char* key,
                                                     IndexOperation operation,
                                                     Transaction* transaction,
                                                     bool find_first) {
    // todo-lab5:
    // 1. 获取根节点
    // 2. 从根节点开始不断向下查找目标key
    // 3. 找到包含该key值的叶子结点停止查找，并返回叶子节点

    if (is_empty()) {
        return {IndexNode{}, false};
    }

    IndexNode node = fetch_node(file_header_->root_page_);
    if (!find_first) {
        while (node.valid() && !node->is_leaf_page()) {
            page_id_t child_page = node->internal_lookup(key);

            node = fetch_node(child_page);
        }
    } else {
        // seek from the beginning of leaves
        while (node.valid() && !node->is_leaf_page()) {
            page_id_t child_page = node->value_at(0);
            node = fetch_node(child_page);
        }
    }
    return {std::move(node), false};
                                                
}

/**
 * @brief 查找指定 key 对应的全部 Rid。
 *
 * @param key 查找的目标key值
 * @param result 用于存放结果的容器
 * @param transaction 事务指针
 * @return bool 返回目标键值对是否存在
 * @note 非唯一索引中，同一 key 的记录可能因分裂分布在多个相邻叶子里。
 *  std::vector<Rid> rids; \n
    for (auto key : keys) { \n
        if (!is_mine(key)) continue;
        rids.clear();
        index_key = (const char*)&key;
        tree->get_value(index_key, &rids, transaction);
    P3: [(5,r1), (7,r2)]
            ↓
    P4: [(7,r3), (7,r4)]
            ↓
    P5: [(9,r5)]
 */
bool BPlusTree::get_value(const char* key, std::vector<Rid>* result, Transaction* transaction) {
    std::lock_guard<std::mutex> tree_lock(root_latch_); // 并发：整棵树的粗粒度互斥
    // todo-lab5:
    // 1. 获取目标 key 所在的叶子结点
    // 2. 找到该 key 的全部记录（非唯一索引可能有多条），把 rid 放入 result
    // 思考：同一 key 的记录跨越多个叶子时，第 1 步找到的叶子是否一定包含第一条？
    // 提示：IndexNode 离开作用域即 unpin。这里的作用域是什么?

    auto [leaf, root_locked] = find_leaf_page(key, IndexOperation::Find, transaction, false);

    if (!leaf.valid()) {
        return false;
    }

    // 向左回溯
    while (true) {
        page_id_t prev_page = leaf->get_prev_leaf();
        if (prev_page == INDEX_LEAF_HEADER_PAGE) {
            break;
        }

        IndexNode prev_leaf = fetch_node(prev_page);

        if (!prev_leaf.valid()) {
            throw InternalError("failed to fetch previous leaf");
        }

        int size = prev_leaf->get_size();

        if (size == 0) {
            // no need to analyze this
            break;
        }
        int cmp = compare_index_key(
            prev_leaf->get_key(size - 1), // check the last one to see whether necessary
            key,
            file_header_->column_types_,
            file_header_->column_lengths_
        );

        if (cmp != 0) {
            // 只有相等才需要进一步考虑, 不可能大于.
            break;
        }
        // 对应上 fetch node 带来的锁定.
        // 其他操作会出问题
        leaf = std::move(prev_leaf);
    }

    // 考虑跨越叶子的操作
    // 这里的 result 保障为空数组吗? 使用什么 vector 操作比较合适?
    // 从对于这个函数的 reference 来看, rids 似乎都是直接声明一个空数组.
    while (true) {
        int start = leaf->lower_bound(key);
        int end = leaf->upper_bound(key);

        for (int i = start; i < end; i++) {
            result->push_back(*leaf->get_rid(i));
        }
        if (end < leaf->get_size()) {
            break;
        }
        page_id_t next_page = leaf->get_next_leaf();
        if (next_page == INDEX_LEAF_HEADER_PAGE) {
            // ? 为什么冠以 HEADER_PAGE 之名
            break;
        }
        IndexNode next_leaf = fetch_node(next_page);
        if (!next_leaf.valid()) {
            throw InternalError("failed to fetch next leaft");
        }
        // 尚未终止? 那就去下一个叶子.
        leaf = std::move(next_leaf);
    }


    return !result->empty();
}

/**
 * @brief  将传入的一个node拆分(Split)成两个结点，在node的右边生成一个新结点new node
 * @param node 需要拆分的结点
 * @return 拆分得到的new_node
 * @note 返回的 IndexNode 拥有新页的 pin；原 node 仍由调用方持有。
 */
IndexNode BPlusTree::split(IndexNode& node) {
    // todo-lab5:
    // 1. 将原结点的键值对平均分配，右半部分分裂为新的右兄弟结点 ok
    //    需要初始化新节点的page_hdr内容 ok
    // 2. 如果新的右兄弟结点是叶子结点，更新新旧节点的prev_leaf和next_leaf指针
    //    为新节点分配键值对，更新旧节点的键值对数记录 ok
    // 3. 如果新的右兄弟结点不是叶子结点，
    //    更新该结点的所有孩子结点的父节点信息(使用BPlusTree::update_child_parent())

    int total_size = node->get_size();
    int left_cnt = total_size / 2;
    int right_cnt = total_size - left_cnt;

    IndexNode rs_new_node = create_node();
    if (!rs_new_node.valid()) {
        throw InternalError("failed to create split node");
    }

    // 构造函数里面, 需要传入 file_header_, 不过有一个封装可以复用.
    rs_new_node->page_header_->next_free_page = INDEX_NO_PAGE;
    rs_new_node->set_parent_page_no(node->get_parent_page_no());
    rs_new_node->set_size(0);

    rs_new_node->insert_pairs(0, 
                              node->get_key(left_cnt), 
                              node->get_rid(left_cnt), 
                              right_cnt
                            );
    node->set_size(left_cnt);
    // buffer_pool_manager_->mark_dirty(node->page_);
    node.mark_dirty(); // 为什么不用 ->
    rs_new_node.mark_dirty();
    rs_new_node->page_header_->is_leaf = node->is_leaf_page();

    if (node->is_leaf_page()) {
        page_id_t next_leaf = node->get_next_leaf();
        
        if (next_leaf == INDEX_LEAF_HEADER_PAGE) {
            file_header_->last_leaf_ = rs_new_node->get_page_no();
        }
        IndexNode next_leaf_node = fetch_node(next_leaf);
        
        if (!next_leaf_node.valid()) {
            throw InternalError("failed to fetch next leaf during split");
        }
        node->set_next_leaf(rs_new_node->get_page_no());
        rs_new_node->set_next_leaf(next_leaf);
        next_leaf_node->set_prev_leaf(rs_new_node->get_page_no());
        rs_new_node->set_prev_leaf(node->get_page_no());
        
        next_leaf_node.mark_dirty();
    } else {
        int start = 0;
        int end = rs_new_node->get_size();

        for (int i = start; i < end; i++) {
            // 逐个到 rid 里面去更新.
            update_child_parent(rs_new_node, i);
        }
    }

    return rs_new_node;
}

/**
 * @brief Insert key & value pair into internal page after split
 * 拆分(Split)后，向上找到old_node的父结点
 * 将new_node的第一个key插入到父结点，其位置在 父结点指向old_node的孩子指针 之后
 * 如果插入后>=maxsize，则必须继续拆分父结点，然后在其父结点的父结点再插入，即需要递归
 * 直到找到的old_node为根结点时，结束递归（此时将会新建一个根R，关键字为key，old_node和new_node为其孩子）
 *
 * @param old_node 分裂后保留左半部分的原结点。
 * @param key 要插入parent的key
 * @param new_node 分裂产生的右兄弟结点。
 * @param transaction 当前事务；不需要并发控制时可为 nullptr。
 * @note 一个结点插入了键值对之后需要分裂，分裂后左半部分的键值对保留在原结点，在参数中称为old_node，
 * 右半部分的键值对分裂为新的右兄弟节点，在参数中称为new_node（参考Split函数来理解old_node和new_node）
 * @note old_node / new_node 的 pin 仍由调用方的 IndexNode 持有。
 */
void BPlusTree::insert_into_parent(IndexNode& old_node,
                                   const char* key,
                                   IndexNode& new_node,
                                   Transaction* transaction) {
    // todo-lab5:
    // 1. 分裂前的结点（原结点, old_node）是否为根结点，如果为根结点需要分配新的root
    // 2. 获取原结点（old_node）的父亲结点
    // 3. 获取key对应的rid，并将(key, rid)插入到父亲结点
    // 4. 如果父亲结点仍需要继续分裂，则进行递归插入
    // 提示：不要手动 unpin；IndexNode 析构会释放 pin。
    if (key == nullptr) {
        throw InternalError("invalid key");
    }

    // 原来节点是否为根节点?
    if (old_node->is_root_page()) {
        // create & insert
        IndexNode new_root = create_node();

        if (!new_root.valid()) { // 修改：检查新根页面是否分配成功
            throw InternalError("failed to create new root");
        }

        // 更新新根节点的信息
        new_root->page_header_->key_count = 0;
        new_root->page_header_->parent_page = INDEX_NO_PAGE;
        new_root->page_header_->is_leaf = false; // 修改：在插入前明确初始化为内部结点
        new_root->page_header_->next_free_page = INDEX_NO_PAGE; // 修改：初始化页面元数据
        new_root->page_header_->previous_leaf_page = INDEX_NO_PAGE; // 修改：内部结点无叶子前驱
        new_root->page_header_->next_leaf_page = INDEX_NO_PAGE; // 修改：内部结点无叶子后继

        new_root->insert(
            old_node->get_key(0),
            {old_node->get_page_no(), -1}
        );
        new_root->insert(
            new_node->get_key(0),
            {new_node->get_page_no(), -1}
        );

        old_node->set_parent_page_no(new_root->get_page_no());
        new_node->set_parent_page_no(new_root->get_page_no());

        file_header_->root_page_ = new_root->get_page_no(); // 修改：新根初始化完成后再更新根页号
        new_root.mark_dirty();

        // old_node / new_node 已在 split() 中标记 Dirty
        return; // 修改：根分裂完成，递归到此结束
    }

    // 修改：只有 old_node 不是根时才读取其父结点
    IndexNode parent = fetch_node(old_node->get_parent_page_no());

    if (!parent.valid()) { // 修改：检查父结点获取是否成功
        throw InternalError("failed to fetch parent node");
    }

    // check size
    // first insert, then check this size
    int old_pos = parent->find_child(&old_node.node());

    parent->insert_pair(
        old_pos + 1,
        key, // 修改：使用参数中的新结点导航 key
        {new_node->get_page_no(), -1}
    );

    parent.mark_dirty(); // 修改：已有父结点的键值对被更新

    // parent 的 count, size 应当已然通过这个调用更新
    if (parent->get_size() == parent->get_max_size()) {
        IndexNode new_parent_right_node = split(parent);

        insert_into_parent(
            parent,
            new_parent_right_node->get_key(0),
            new_parent_right_node,
            transaction
        );
    }
}

/**
 * @brief 将指定键值对插入到B+树中
 * @param key 要插入的键。
 * @param value 键对应的 Rid。
 * @param transaction 事务指针
 * @return page_id_t 插入到的叶结点的page_no
 * @throws DuplicateKeyError 唯一索引中已存在相同 key，此时树保持不变。
 * @pre 调用方不会重复插入完全相同的 (key, value)。
 */
page_id_t BPlusTree::insert_entry(const char* key, const Rid& value, Transaction* transaction) {
    // todo-lab5:
    // 1. 若 is_unique() 且 key 已存在，抛出 DuplicateKeyError
    // 2. 查找 (key, value) 应该插入到哪个叶子节点
    // 3. 在该叶子节点中插入键值对
    // 4. 如果结点已满，分裂结点，并把新结点的相关信息插入父节点
    // 提示：IndexNode 离开作用域即 unpin；若当前叶子是最右叶子，更新 file_header_->last_leaf_。

    if (key == nullptr) {
        throw InternalError("invalid key");
    }

    std::lock_guard<std::mutex> tree_lock(root_latch_); // 并发：覆盖唯一性检查和后续插入

    // 1. UNIQUE 索引：插入前检查 key 是否已经存在
    // 避免拒绝重复键时留下任何树结构修改
    if (is_unique() && !is_empty()) {
        // 已持有 tree_lock，不能再调用会获取同一把锁的 get_value()
        auto [candidate, root_locked] = find_leaf_page(
            key, IndexOperation::Find, transaction
        );
        if (!candidate.valid()) {
            throw InternalError("failed to find unique index leaf");
        }
        Rid* existing = nullptr;
        if (candidate->leaf_lookup(key, &existing)) {
            throw DuplicateKeyError();
        }
    }

    // 2. 处理删除最后一条记录后的空树状态
    if (is_empty()) {
        IndexNode root = create_node();
        if (!root.valid()) {
            throw InternalError("failed to create root");
        }

        root->page_header_->is_leaf = true;
        root->page_header_->next_free_page = INDEX_NO_PAGE;
        root->set_parent_page_no(INDEX_NO_PAGE);
        root->set_size(0);
        root->set_prev_leaf(INDEX_LEAF_HEADER_PAGE);
        root->set_next_leaf(INDEX_LEAF_HEADER_PAGE);

        root->insert(key, value);
        root.mark_dirty();

        // 重新连接叶子链表哨兵
        IndexNode sentinel = fetch_node(INDEX_LEAF_HEADER_PAGE);
        if (!sentinel.valid()) {
            throw InternalError("failed to fetch leaf sentinel");
        }

        sentinel->set_next_leaf(root->get_page_no());
        sentinel->set_prev_leaf(root->get_page_no());
        sentinel.mark_dirty();

        set_root_page(root->get_page_no());
        file_header_->first_leaf_ = root->get_page_no();
        file_header_->last_leaf_ = root->get_page_no();

        return root->get_page_no();
    }

    // 3. 从根结点找到插入位置所在的叶子
    auto [leaf, root_locked] = find_leaf_page(
        key,
        IndexOperation::Insert,
        transaction
    );

    if (!leaf.valid()) {
        throw InternalError("failed to find insertion leaf");
    }

    // 4. 普通索引允许重复 key
    // 沿叶子链表向右，找到相同 key 的 最右 插入位置
    if (!is_unique()) {
        while (true) {
            page_id_t next_page = leaf->get_next_leaf();

            if (next_page == INDEX_LEAF_HEADER_PAGE) {
                break;
            }

            IndexNode next_leaf = fetch_node(next_page);
            if (!next_leaf.valid()) {
                throw InternalError("failed to fetch next leaf");
            }

            if (next_leaf->get_size() == 0) {
                throw InternalError("unexpected empty leaf");
            }

            int cmp = compare_index_key(
                next_leaf->get_key(0),
                key,
                file_header_->column_types_,
                file_header_->column_lengths_
            );

            // 下一个叶子的最小 key 已经大于目标
            if (cmp > 0) {
                break;
            }

            leaf = std::move(next_leaf);
        }
    }

    // 5. 在叶子内部找到有序插入位置
    // upper_bound 保证重复 key 插入在已有相同 key 后面
    int insert_pos = leaf->upper_bound(key);

    leaf->insert_pair(insert_pos, key, value);
    leaf.mark_dirty();

    // 6. 如果插入改变了叶子的最小 key，
    // 需要同步更新祖先结点的导航 key
    if (insert_pos == 0) {
        update_ancestor_keys(leaf);
    }

    page_id_t inserted_page = leaf->get_page_no();

    // 7. 结点达到临时最大容量，需要进行分裂
    if (leaf->get_size() == leaf->get_max_size()) {
        int left_count = leaf->get_size() / 2;

        IndexNode right_node = split(leaf);
        if (!right_node.valid()) {
            throw InternalError("failed to split leaf");
        }

        // 判断新插入的索引项最终位于左结点还是右结点
        // 这个一开始没考虑到
        if (insert_pos >= left_count) {
            inserted_page = right_node->get_page_no();
        }

        // 将新右结点的导航项插入父结点
        insert_into_parent(
            leaf,
            right_node->get_key(0),
            right_node,
            transaction
        );
    }

    return inserted_page;

}

/**
 * @brief 删除 B+ 树中的一条 (key, rid)。
 * @param key 要删除的key值
 * @param rid 要删除的记录位置；同一 key 的其他记录保留
 * @param transaction 事务指针
 * @return 该 (key, rid) 存在并被删除时返回 true
 */
bool BPlusTree::delete_entry(const char* key, const Rid& rid, Transaction* transaction) {
    // todo-lab5:
    // 1. 获取 (key, rid) 所在的叶子结点；与 get_value 一样，它可能不在第一次找到的叶子里
    // 可能在左边
    // 2. 只删除这一条键值对（同一 key 的其他记录保留）
    // 3. 如果删除成功需要调用 coalesce_or_redistribute 处理合并或重分配

    if (key == nullptr) {
        throw InternalError("invalid key");
    }
    std::lock_guard<std::mutex> tree_lock(root_latch_); // 并发：删除与读写互斥

    // 1. 找到可能包含目标 key 的叶子
    auto find_result = find_leaf_page(
        key, IndexOperation::Delete, transaction
    );
    IndexNode leaf = std::move(find_result.first);

    if (!leaf.valid()) {
        return false;
    }

    // 2. 向左回溯，定位重复 key 的最左侧叶子
    while (true) {
        page_id_t prev_page = leaf->get_prev_leaf();

        if (prev_page == INDEX_LEAF_HEADER_PAGE) {
            break;
        }

        IndexNode prev_leaf = fetch_node(prev_page);
        if (!prev_leaf.valid()) {
            throw InternalError("failed to fetch previous leaf");
        }

        int size = prev_leaf->get_size();
        if (size == 0) {
            break;
        }

        int cmp = compare_index_key(
            prev_leaf->get_key(size - 1),
            key,
            file_header_->column_types_,
            file_header_->column_lengths_
        );

        if (cmp != 0) {
            break;
        }

        leaf = std::move(prev_leaf);
    }

    // 遍历所有可能包含目标 key 的叶子
    while (true) {
        int start = leaf->lower_bound(key);
        int end = leaf->upper_bound(key);
        // 经典 lower/upper_bound 寻找, 确定上下界

        for (int pos = start; pos < end; ++pos) {

            // key 已匹配，现在精确匹配 RID
            if (*leaf->get_rid(pos) != rid) {
                continue;
            }

            bool first_key_deleted = (pos == 0);

            // 4. 删除指定 (key, RID)
            leaf->remove(key, rid);
            leaf.mark_dirty();

            // 5. 如果最小 key 改变，更新祖先导航项
            // 空结点需要交给下溢处理逻辑
            if (first_key_deleted && leaf->get_size() > 0) {
                update_ancestor_keys(leaf);
            }

            // 6. 检查容量并修复树结构
            // 根结点需要单独处理空树等特殊情况
            if (leaf->is_root_page() ||
                leaf->get_size() < leaf->get_min_size()) {

                coalesce_or_redistribute(leaf, transaction);
            }

            return true;
        }

        // 当前叶子已经出现更大的 key
        // 后续叶子不会再包含目标
        if (end < leaf->get_size()) {
            return false;
        }

        page_id_t next_page = leaf->get_next_leaf();

        if (next_page == INDEX_LEAF_HEADER_PAGE) {
            break;
        }

        IndexNode next_leaf = fetch_node(next_page);
        if (!next_leaf.valid()) {
            throw InternalError("failed to fetch next leaf");
        }
        if (next_leaf->get_size() == 0) {
            throw InternalError("unexpected empty leaf");
        }

        // 下一叶子的最小 key 已经超过目标
        int cmp = compare_index_key(
            next_leaf->get_key(0),
            key,
            file_header_->column_types_,
            file_header_->column_lengths_
        );

        if (cmp > 0) {
            break;
        }

        leaf = std::move(next_leaf);
    }

    // 没找到完全匹配的 (key, RID)
    return false;
}

// 发现决定由谁来设置 mark_dirty, 是一种 API 设计的好问题.

/**
 * @brief 用于处理合并和重分配的逻辑，用于删除键值对后调用
 *
 * @param node 执行完删除操作的结点
 * @param transaction 事务指针
 * @param root_is_latched 传出参数：根节点是否上锁，用于并发操作
 * @return 是否需要删除结点
 * @note User needs to first find the sibling of input page.
 * If sibling's size + input page's size >= 2 * page's minsize, then redistribute.
 * Otherwise, merge(Coalesce).
 */
bool BPlusTree::coalesce_or_redistribute(IndexNode& node, Transaction* transaction, bool* root_is_latched) {
    // todo-lab5:
    // 1. 判断node结点是否为根节点
    //    1.1 如果是根节点，需要调用AdjustRoot() 函数来进行处理，返回根节点是否需要被删除
    //    1.2 如果不是根节点，并且不需要执行合并或重分配操作，则直接返回false，否则执行2
    // 2. 获取node结点的父亲结点
    // 3. 寻找node结点的兄弟结点（优先选取前驱结点）
    // 4. 如果node结点和兄弟结点的键值对数量之和，能够支撑两个B+树结点（即node.size+neighbor.size >=
    // NodeMinSize*2)，则只需要重新分配键值对（调用Redistribute函数）
    // 5. 如果不满足上述条件，则需要合并两个结点，将右边的结点合并到左边的结点（调用Coalesce函数）

    if (!node.valid()) {
        throw InternalError("invalid node for redistribution");
    }

    if (node->is_root_page()) {
        return adjust_root(node);
    }

    // 容量仍然合法，无需修复
    if (node->get_size() >= node->get_min_size()) {
        return false;
    }

    // step 2 in requirements
    IndexNode parent = fetch_node(node->get_parent_page_no());
    if (!parent.valid()) {
        throw InternalError("failed to fetch parent node");
    }

    // 找到当前结点在父结点中的位置
    int index = parent->find_child(&node.node());

    // 优先选择左兄弟；若当前结点是第一个孩子，则选择右兄弟
    int neighbor_index = (index > 0) ? index - 1 : index + 1;

    // 超出 size 的错误处理
    if (neighbor_index >= parent->get_size()) {
        throw InternalError("no valid sibling for redistribution");
    }

    IndexNode neighbor_node = fetch_node(
        parent->value_at(neighbor_index)
    );

    if (!neighbor_node.valid()) {
        throw InternalError("failed to fetch sibling node");
    }

    // 5. 判断两个结点能否通过重新分配恢复合法容量
    int total_size = node->get_size() + neighbor_node->get_size();
    int min_size = node->get_min_size();

    if (total_size >= 2 * min_size) {
        // 两个结点都有足够空间维持最小容量
        redistribute(neighbor_node, node, parent, index);
        return false;
    }

    // 无法维持两个合法结点，合并为一个
    // coalesce 内部负责更新父结点，并在需要时向上递归
    coalesce(
        neighbor_node,
        node,
        parent,
        index,
        transaction,
        root_is_latched
    );

    return true;
}

/**
 * @brief 用于当根结点被删除了一个键值对之后的处理
 * @param old_root_node 原根节点
 * @return bool 根结点是否需要被删除
 * @note size of root page can be less than min size and this method is only called within coalesce_or_redistribute()
 */
bool BPlusTree::adjust_root(IndexNode& old_root_node) {
    // todo-lab5:
    // 1. 如果old_root_node是内部结点，并且大小为1，则直接把它的孩子更新成新的根结点
    // 2. 如果old_root_node是叶结点，且大小为0，则直接更新root page
    // 3. 除了上述两种情况，不需要进行操作
    if (!old_root_node.valid() || !old_root_node->is_root_page()) {
        throw InternalError("invalid root node");
    }

    // 情况 1：内部根结点只剩一个孩子
    // 删除这一层根结点，让唯一的孩子成为新根
    if (!old_root_node->is_leaf_page() &&
        old_root_node->get_size() == 1) {

        page_id_t child_page_no = old_root_node->value_at(0);
        IndexNode child = fetch_node(child_page_no);

        if (!child.valid()) {
            throw InternalError("failed to fetch new root child");
        }

        old_root_node->remove_and_return_only_child();
        old_root_node.mark_dirty();

        // 新根不再有父结点
        child->set_parent_page_no(INDEX_NO_PAGE);
        child.mark_dirty();

        // 更新索引文件头
        set_root_page(child_page_no);

        // 原根结点已从有效树结构中移除
        record_page_deletion();

        return true;
    }

    // 情况 2：根结点是叶子，且最后一条记录已被删除
    if (old_root_node->is_leaf_page() &&
        old_root_node->get_size() == 0) {

        IndexNode sentinel = fetch_node(INDEX_LEAF_HEADER_PAGE);

        if (!sentinel.valid()) {
            throw InternalError("failed to fetch leaf sentinel");
        }

        // 空树中，叶子链表哨兵指向自身
        sentinel->set_prev_leaf(INDEX_LEAF_HEADER_PAGE);
        sentinel->set_next_leaf(INDEX_LEAF_HEADER_PAGE);
        sentinel.mark_dirty();

        // 索引树变为空树
        set_root_page(INDEX_NO_PAGE);
        file_header_->first_leaf_ = INDEX_LEAF_HEADER_PAGE;
        file_header_->last_leaf_ = INDEX_LEAF_HEADER_PAGE;

        record_page_deletion();

        return true;
    }

    // 情况 3：根结点仍然合法，无需调整
    return false;
}

/**
 * @brief 重新分配node和兄弟结点neighbor_node的键值对
 * Redistribute key & value pairs from one page to its sibling page. If index == 0, move sibling page's first key
 * & value pair into end of input "node", otherwise move sibling page's last key & value pair into head of input "node".
 *
 * @param neighbor_node sibling page of input "node"
 * @param node input from method coalesceOrRedistribute()
 * @param parent the parent of "node" and "neighbor_node"
 * @param index node在parent中的rid_idx
 * @note node是之前刚被删除过一个key的结点
 * index=0，则neighbor是node后继结点，表示：node(left)      neighbor(right)
 * index>0，则neighbor是node前驱结点，表示：neighbor(left)  node(right)
 * 注意更新parent结点的相关kv对
 */
void BPlusTree::redistribute(IndexNode& neighbor_node, IndexNode& node, IndexNode& parent, int index) {
    // todo-lab5:
    // 1. 通过index判断neighbor_node是否为node的前驱结点
    // 2. 从neighbor_node中移动一个键值对到node结点中
    // 3. 更新父节点中的相关信息，并且修改移动键值对对应孩字结点的父结点信息（update_child_parent函数）
    // 注意：neighbor_node的位置不同，需要移动的键值对不同，需要分类讨论
    // index > 0：neighbor 是左兄弟
    if (index > 0) {
        int last = neighbor_node->get_size() - 1;

        // 将左兄弟的最后一个键值对移动到 node 开头
        node->insert_pair(
            0,
            neighbor_node->get_key(last),
            *neighbor_node->get_rid(last)
        );

        neighbor_node->erase_pair(last);

        // 内部结点：被移动的孩子现在属于 node
        if (!node->is_leaf_page()) {
            update_child_parent(node, 0);
        }

        // node 的最小 key 已改变
        parent->set_key(index, node->get_key(0));
    } else {
        // index == 0：neighbor 是右兄弟
        int insert_pos = node->get_size();

        // 将右兄弟的第一个键值对移动到 node 末尾
        node->insert_pair(
            insert_pos,
            neighbor_node->get_key(0),
            *neighbor_node->get_rid(0)
        );

        neighbor_node->erase_pair(0);

        // 内部结点：更新被移动孩子的 parent_page
        if (!node->is_leaf_page()) {
            update_child_parent(node, insert_pos);
        }

        // 更新两个孩子在父结点中的导航 key
        parent->set_key(0, node->get_key(0));
        parent->set_key(1, neighbor_node->get_key(0));
    }

    node.mark_dirty();
    neighbor_node.mark_dirty();
    parent.mark_dirty();

    // 如果 parent 的最小 key 改变，继续向祖先传播
    update_ancestor_keys(parent);
}

/**
 * @brief 合并(Coalesce)函数是将node和其直接前驱进行合并，
 * 也就是和它左边的neighbor_node进行合并；
 * 假设node一定在右边。如果上层传入的index=0，说明node在左边，
 * 那么交换node和neighbor_node，保证node在右边；
 * 合并到左结点，实际上就是删除了右结点；
 * Move all the key & value pairs from one page to its sibling page, and notify buffer pool manager to delete this page.
 * Parent page must be adjusted to take info of deletion into account. Remember to deal with coalesce or redistribute
 * recursively if necessary.
 *
 * @param neighbor_node sibling page of input "node" (neighbor_node是node的前结点)
 * @param node input from method coalesceOrRedistribute() (node结点是需要被删除的)
 * @param parent parent page of input "node"
 * @param index node在parent中的rid_idx
 * @param transaction 当前事务；不需要并发控制时可为 nullptr。
 * @param root_is_latched 传出根结点的加锁状态。
 * @return true means parent node should be deleted, false means no deletion happend
 * @note Assume that *neighbor_node is the left sibling of *node (neighbor -> node)
 */
bool BPlusTree::coalesce(IndexNode& neighbor_node,
                         IndexNode& node,
                         IndexNode& parent,
                         int index,
                         Transaction* transaction,
                         bool* root_is_latched) {
    // todo-lab5:
    // 1. 用index判断neighbor_node是否为node的前驱结点，若不是则交换两个结点，让neighbor_node作为左结点，node作为右结点
    // 2. 把node结点的键值对移动到neighbor_node中，并更新node结点孩子结点的父节点信息（调用update_child_parent函数）
    // 3. 释放和删除node结点，并删除parent中node结点的信息，返回parent是否需要被删除
    // 提示：如果是叶子结点且为最右叶子结点，需要更新file_header_.last_leaf

    // 1. 确定左右结点
    // index == 0 时，node 在左、neighbor 在右
    // index > 0  时，neighbor 在左、node 在右
    IndexNode& left = (index == 0)
        ? node : neighbor_node;

    IndexNode& right = (index == 0)
        ? neighbor_node : node;

    // 右结点在 parent 中对应的导航项位置
    int right_index = (index == 0) ? 1 : index;

    // 2. 将右结点所有键值对追加到左结点
    int left_old_size = left->get_size();
    int right_size = right->get_size();

    if (right_size > 0) {
        left->insert_pairs(
            left_old_size,
            right->get_key(0),
            right->get_rid(0),
            right_size
        );
    }

    // 3. 维护孩子父指针或叶子双向链表
    if (!left->is_leaf_page()) {
        // 内部结点：右结点原有的孩子全部转移到 left
        for (int i = left_old_size; i < left->get_size(); ++i) {
            update_child_parent(left, i);
        }
    } else {
        // 叶子结点：从链表中移除右结点
        unlink_leaf(right);

        // 如果被移除的是最后一个叶子
        if (file_header_->last_leaf_ == right->get_page_no()) {
            file_header_->last_leaf_ = left->get_page_no();
        }
    }

    left.mark_dirty();

    // 4. 从父结点删除指向右结点的导航项
    parent->erase_pair(right_index);

    // 左结点可能原本为空，合并后最小 key 已改变
    // 需要修正父结点中指向 left 的导航 key
    if (parent->get_size() > 0) {
        parent->set_key(
            right_index - 1,
            left->get_key(0)
        );
    }

    parent.mark_dirty();

    // 5. 更新父结点的祖先导航信息
    if (parent->get_size() > 0) {
        update_ancestor_keys(parent);
    }

    // 6. 右结点已经从有效树结构中移除
    record_page_deletion();

    // 父结点可能因此下溢，递归修复
    // interesting. 这一块都是用 bool 来作为统一表达.
    return coalesce_or_redistribute(
        parent,
        transaction,
        root_is_latched
    );
}

/**
 * @brief 将索引扫描位置转换为表记录位置 Rid。
 *
 * @param position 叶子页号和页内槽号。
 * @return 对应索引项保存的 Rid。
 * @note IndexPosition 描述索引内部位置，Rid 描述表记录位置，二者含义不同。
 */
Rid BPlusTree::get_rid(const IndexPosition& position) const {
    IndexNode node = fetch_node(position.page_no);
    if (!node.valid() || position.slot_no < 0 || position.slot_no >= node->get_size()) {
        throw IndexEntryNotFoundError();
    }
    // ? interesting , 这个 guard 提供的生命周期是怎样的?
    // 这个指针持续到刚好被调用完毕吗?
    return *node->get_rid(position.slot_no);
}

/**
 * @brief 返回整棵树中第一个 key >= 目标 key 的索引项位置。
 *
 * @param key 目标 key
 * @return IndexPosition 可作为 IndexScan 的起点
 * @note 位置规范：若结果恰好落在某个非最后叶子的末尾（slot_no == size），应改为下一叶子的
 *       第 0 个槽；若所有 key 都小于目标 key，返回 leaf_end()。这样得到的位置才能与
 *       IndexScan::next() 产生的位置直接比较。
 */
IndexPosition BPlusTree::lower_bound(const char* key) {
    // todo-lab5:
    // 1. 找到可能包含目标 key 的叶子，并在叶子内定位
    // 2. 按上面的位置规范调整返回值
    // 思考：非唯一索引中，“第一个 >= key”的索引项可能在哪个叶子里？

    if (key == nullptr) {
        throw InternalError("invalid key");
    }
    if (is_empty()) {
        return leaf_end();
    }

    auto [leaf, root_locked] = find_leaf_page(
        key, IndexOperation::Find, nullptr
    );
    if (!leaf.valid()) {
        throw InternalError("failed to find lower bound leaf");
    }

    // 前一个叶子可能仍然保存着相同 key；退回到第一个 >= key 的叶子
    while (leaf->get_prev_leaf() != INDEX_LEAF_HEADER_PAGE) {
        IndexNode prev = fetch_node(leaf->get_prev_leaf());
        if (!prev.valid()) {
            throw InternalError("failed to fetch previous leaf");
        }
        if (prev->get_size() == 0) {
            break;
        }
        int cmp = compare_index_key(
            prev->get_key(prev->get_size() - 1), key,
            file_header_->column_types_, file_header_->column_lengths_
        );
        if (cmp < 0) {
            break;
        }
        leaf = std::move(prev);
    }

    // 页内找不到则顺着叶子链表向右，返回规范化后的扫描位置
    while (true) {
        int pos = leaf->lower_bound(key);
        if (pos < leaf->get_size()) {
            return {.page_no = leaf->get_page_no(), .slot_no = pos};
        }
        page_id_t next_page = leaf->get_next_leaf();
        if (next_page == INDEX_LEAF_HEADER_PAGE) {
            return leaf_end();
        }
        leaf = fetch_node(next_page);
        if (!leaf.valid()) {
            throw InternalError("failed to fetch next leaf");
        }
    }
}

/**
 * @brief 返回整棵树中第一个 key > 目标 key 的索引项位置。
 *
 * @param key 目标 key
 * @return IndexPosition 可作为 IndexScan 的终点
 * @note 位置规范与 lower_bound() 相同。
 */
IndexPosition BPlusTree::upper_bound(const char* key) {
    // todo-lab5:
    // 1. 找到可能包含目标 key 的叶子，并在叶子内定位
    // 2. 按 lower_bound() 的位置规范调整返回值

    if (key == nullptr) {
        throw InternalError("invalid key");
    }
    if (is_empty()) {
        return leaf_end();
    }

    auto [leaf, root_locked] = find_leaf_page(
        key, IndexOperation::Find, nullptr
    );
    if (!leaf.valid()) {
        throw InternalError("failed to find upper bound leaf");
    }

    // 如果前一叶子的最大 key 仍 > target，先向左回溯
    while (leaf->get_prev_leaf() != INDEX_LEAF_HEADER_PAGE) {
        IndexNode prev = fetch_node(leaf->get_prev_leaf());
        if (!prev.valid()) {
            throw InternalError("failed to fetch previous leaf");
        }
        if (prev->get_size() == 0) {
            break;
        }
        int cmp = compare_index_key(
            prev->get_key(prev->get_size() - 1), key,
            file_header_->column_types_, file_header_->column_lengths_
        );
        if (cmp <= 0) {
            break;
        }
        leaf = std::move(prev);
    }

    // 页内找不到则顺着叶子链表向右，直到第一个 > key 的位置
    while (true) {
        int pos = leaf->upper_bound(key);
        if (pos < leaf->get_size()) {
            return {.page_no = leaf->get_page_no(), .slot_no = pos};
        }
        page_id_t next_page = leaf->get_next_leaf();
        if (next_page == INDEX_LEAF_HEADER_PAGE) {
            return leaf_end();
        }
        leaf = fetch_node(next_page);
        if (!leaf.valid()) {
            throw InternalError("failed to fetch next leaf");
        }
    }
}

/**
 * @brief 指向最后一个叶子的最后一个结点的后一个
 * 用处在于可以作为IndexScan的最后一个
 *
 * @return IndexPosition
 */
IndexPosition BPlusTree::leaf_end() const {
    IndexNode node = fetch_node(file_header_->last_leaf_);
    if (!node.valid()) {
        throw InternalError("failed to fetch last leaf for index scan");
    }
    return {.page_no = file_header_->last_leaf_, .slot_no = node->get_size()};
}

/**
 * @brief 指向第一个叶子的第一个结点
 * 用处在于可以作为IndexScan的第一个
 *
 * @return IndexPosition
 */
IndexPosition BPlusTree::leaf_begin() const { 
    return {.page_no = file_header_->first_leaf_, .slot_no = 0}; 
}

/**
 * 基于给定的页号和文件描述符, 返回 IndexNode
 * 具体返回, 则是 file_header_ 的提交指针, 以及 PageGuard move 后的一个原始 guard
 */
IndexNode BPlusTree::fetch_node(page_id_t page_no) const {
    PageGuard guard = 
        buffer_pool_manager_->fetch_page_guard(
            PageId{.fd = file_descriptor_, .page_no = page_no}
        );
    return {file_header_.get(), std::move(guard)};
}

IndexNode BPlusTree::create_node() {
    PageId new_page_id = {.fd = file_descriptor_, .page_no = INVALID_PAGE_ID};
    PageGuard guard = buffer_pool_manager_->new_page_guard(&new_page_id);
    if (!guard) {
        return {};
    }
    file_header_->page_count_++;
    return {file_header_.get(), std::move(guard)};
}

void BPlusTree::update_ancestor_keys(IndexNode& node) {
    page_id_t current_page = node->get_page_no();
    while (true) {
        IndexNode current = fetch_node(current_page);
        if (!current.valid() || current->get_parent_page_no() == INDEX_NO_PAGE) {
            break;
        }
        IndexNode parent = fetch_node(current->get_parent_page_no());
        if (!parent.valid()) {
            break;
        }
        const int rank = parent->find_child(&current.node());
        if (memcmp(parent->get_key(rank), current->get_key(0), file_header_->key_length_) == 0) {
            break;
        }
        parent->set_key(rank, current->get_key(0));
        parent.mark_dirty();
        current_page = parent->get_page_no();
    }
}

// 框架辅助：调用即可。这段失败回滚是框架内部实现，作业不要模仿。
void BPlusTree::unlink_leaf(IndexNode& leaf) {
    if (!leaf.valid() || !leaf->is_leaf_page()) {
        throw InternalError("unlink_leaf requires a valid leaf node");
    }

    const page_id_t leaf_page = leaf->get_page_no();
    const page_id_t prev_page = leaf->get_prev_leaf();
    const page_id_t next_page = leaf->get_next_leaf();

    {
        IndexNode prev = fetch_node(prev_page);
        if (!prev.valid()) {
            throw InternalError("unlink_leaf failed to fetch previous leaf");
        }
        prev->set_next_leaf(next_page);
        prev.mark_dirty();
    }
    {
        IndexNode next = fetch_node(next_page);
        if (!next.valid()) {
            IndexNode prev = fetch_node(prev_page);
            if (prev.valid()) {
                prev->set_next_leaf(leaf_page);
                prev.mark_dirty();
            }
            throw InternalError("unlink_leaf failed to fetch next leaf; previous link rolled back");
        }
        next->set_prev_leaf(prev_page);
        next.mark_dirty();
    }
}

void BPlusTree::record_page_deletion() { file_header_->page_count_--; }

/**
 * node 是父节点, child_idx 是从它开始访问 children
 */
void BPlusTree::update_child_parent(IndexNode& node, int child_idx) {
    if (!node.valid() || node->is_leaf_page()) {
        return;
    }
    IndexNode child = fetch_node(node->value_at(child_idx));
    if (!child.valid()) {
        return;
    }
    child->set_parent_page_no(node->get_page_no());
    child.mark_dirty();
}
