# 实验五 RUCBASE-Lab2 索引管理实验

**题目：** B+ 树索引的查找、插入、删除及并发控制  
**姓名：** 田家铭
**学号：** 2024201556  
**实验时间：** 待填写（报告整理时间：2026-11-29）

计算机配置：Dell PowerEdge T640 服务器；2 颗 Intel Xeon Silver 4214 CPU @ 2.20 GHz，x86_64 架构。系统可见内存约 1510.58 GiB（1.48 TiB）；项目所在分区为 /dev/sda2，文件系统为 ext4，容量约 14.44 TiB。

操作系统：Ubuntu 22.04.3 LTS，Linux 内核版本 6.8.0-90-generic。

编程工具：GCC/G++ 13.1.0（Ubuntu 13.1.0-8ubuntu1~22.04）、CMake/CTest 3.22.1、Git 2.55.0、Python 3.10.12。

实验在 dell-PowerEdge-T640 主机的 Linux 环境中完成，工作目录是 ~/proj/rucbase-lab。代码采用 C++20，通过 CMake 的 debug preset 组织构建，使用 -j 4 并行编译，使用 GoogleTest 和 CTest 运行测试。页面大小为 4096 bytes，默认 Buffer Pool 配置为 65536 个 frames，页面数据区合计 256 MiB；各项测试还会按场景单独设置缓冲池大小。

## 1. 实验结果及分析

### 1.1 实验目标与收获

本次实验在 RUCBase-Lab1 的页面与缓冲池基础上实现 B+ 树索引管理。目标包括页内与树级查找、有序插入及分裂、精确删除及结构修复、普通/唯一索引语义和并发访问。

我在实验中完善了对于索引的理解：索引的印象不再只是一种能加快访问的东西，而是具体的文件，存在于一个个 page 之中，同样遵从上一个实验里面的生命周期机制。其加快的机制，就是让 key 能够快速对应到 records，而非遍历地获取；此外，还有对于函数 API 设计划分的经验：`mark_dirty` 应当有一个由下层来做到的规范以免重复调用，`coalesce` `redistribute` 及其上层可以统一用 `bool` 作为返回值，这这样就可以在这个范围内互相直接 return 一个函数调用。

此外，还有关于内存里面的 bytes 及其 interpretation 的理解。`key` 因为类型多，且可以组合难以捉摸，故而选用 `char *` 作为指针，由 Index 视情况解读。这也进一步决定了一个 page 里面可以放多少个 key-rid pairs。相比之下，rid 就尺寸固定，故而直接定义其类型的指针。此前了解到 Arrow 等高性能内存 layout 设计，当时不甚理解，现在可以回去再好好了解之。

### 1.2 页面组织与核心数据结构

索引以一个文件管理多张 4096 B 的页面。0 号页保存 IndexFileHeader，1 号页是叶子链表哨兵，2 号页是初始化时的根叶子。文件头保存 root_page_、first_leaf_、last_leaf_、page_count_、tree_order_、复合键长度、列类型及列长度等。IndexPageHeader 记录 parent_page、key_count、is_leaf、前后叶子页号。

结点的内容由“定长 key 字节数组 + Rid 数组”组成；`get_key(i)` 与 `get_rid(i)` 按相同位置访问键值对。叶结点 Rid 指向表记录的 `page_no/slot_no`；内部结点使用 Rid.page_no 存储孩子页号，且每条导航 key 等于对应孩子子树的最小 key。对复合键，`compare_index_key()` 按 `column_types_` 与 `column_lengths_` 逐列比较，避免直接比较整块原始字节带来的类型语义错误。

IndexNode 持有 PageGuard 和不拥有页面的 BPlusTreeNode 视图：`node->method()` 访问页内结构，`node.mark_dirty()` 标记当前 Guard 的修改；Guard 析构时自动 unpin。这将数据访问、页面所有权和缓存写回责任分开。

### 1.3 查找、插入与删除实现

查找：页内 `lower_bound()/upper_bound()` 采用二分查找，分别返回第一个 key ≥ target 和第一个 key > target 的位置；`internal_lookup()` 使用 `upper_bound()` 决定子树，`find_leaf_page()` 从根逐层访问叶子。普通索引可能有跨叶重复 key，get_value() 因而先按 key 定位候选叶，再向左回溯重复区间起点，沿叶链向右收集对应的全部 Rid。

插入：先检查唯一索引是否已存在相同 key；非唯一索引允许重复，页内通过 `upper_bound()` 将新记录插入当前叶子相同 key 之后。页内 `insert_pairs()` 对键数组和 Rid 数组分别进行 `memmove/memcpy`；若达到临时最大容量，则 split() 将右半记录移入新页，维护叶链或孩子父指针；`insert_into_parent()` 为右孩子插入导航项，必要时向上分裂并创建新根。最小 key 变化使用 `update_ancestor_keys()` 修复祖先导航信息。

删除：`delete_entry()` 通过 key 确定候选叶、沿链处理跨叶重复项，再以 (key, Rid) 双条件精确匹配，调用页内 `remove()/erase_pair()`。结点不足半满时由 `coalesce_or_redistribute()` 选择左/右兄弟：若两个结点足以分别达到最小容量则 `redistribute()` 借键，否则 `coalesce()` 将右页并入左页、删除父结点中对应导航项，并递归处理父结点；`adjust_root()` 处理根只剩一个孩子或最后一条记录被删除的情况。删除只需要考虑 `Underflow`，不会出现类似插入那样的递归拆分。直接 `redistribute` 就 OK 了。

### 1.4 一些实现细节

（1）容量：本实现 `get_max_size() = tree_order_ + 1` 为临时插入预留槽位，非根结点修复后必须满足 `get_min_size() ≤ size < get_max_size()`；

（2）导航：内部结点每项必须满足 `key[i] = child[i]` 子树的最小 key；插入或删除首键可能需要更新父结点，不能只在 Split/Coalesce 时修复。

（3）链表：叶子双向链接，文件头 `first_leaf_/last_leaf_` 与 1 号哨兵的前后指针必须一致；最右叶分裂和最右叶合并均需要更新端点。

（4）唯一约束：`DuplicateKeyError` 应在任何结构修改之前抛出，树状态不变；普通索引则需要保留跨叶重复记录。

（5）生命周期：返回和移动 IndexNode 应保持 PageGuard 的独占管理，不手动 unpin；标记 Dirty 的责任以发生写入的路径为准。

（6）有 `node` `mark_dirty` 等使用 `.` 来调用的，因为 `IndexNode` 的 `operator->()` 返回的是另一个对象
`.` 访问 `IndexNode` 自身的方法；`->` 被重载为访问它内部的 `BPlusTreeNode` 。`BPlusTreeNode* operator->() noexcept { return &view_; }`

## 2. 可能存在的性能瓶颈分析

### 2.1 页面访问与比较代价

B+ 树单次点查找需要沿根到叶逐层获取页面，I/O 复杂度近似 $O(h)$，页内二分比较为 $O(\log m)$，其中 $h$ 为树高、$m$ 为单页索引项数。多列复合键比较需要依次解析类型并比较列值，频繁比较的常数成本较高；在叶链上跨页查找大量重复 key 时还会增加额外页面访问。

### 2.2 页内数据移动与结构更新

页内 `insert_pairs()/erase_pair()` 使用 ``memmove` 移动连续键值数组，也许可以对于这类操作进行多次归并为一次的设计，或者采用更加惰性的策略，尽量在原位完成多次操作，有必要才真正移动。

### 2.3 并发粒度与锁竞争

以 `root_latch_` 对整棵树进行粗粒度互斥能降低实现复杂度、满足本实验任务 4 的基本思路，但会串行化不同叶子的独立操作，在高并发下产生热点。若后续性能成为目标，可以再开细粒度锁，或者换用其他索引实现。

## 3. 实验总结（不超过 100 字）

本实验实现了 B+ 树索引查找、插入分裂、删除合并及页级维护，理解了复合键布局、叶链表与父子导航不变式。测试发现二分查找边界错误、范围查询缺失和并发同步问题，已定位并修复。个人体会详见 1.1。

