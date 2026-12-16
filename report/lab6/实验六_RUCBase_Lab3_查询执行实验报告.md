# 实验六 RUCBase-Lab3 查询执行实验

**题目：** 元数据管理、DDL/DML 执行算子与排序归并连接  
**姓名：** 田家铭  
**学号：** 2024201556  
**实验时间：** 2026-12  
**代码版本：** [Exyeus/T_IM-rucbase · 1e3fb43](https://github.com/Exyeus/T_IM-rucbase/tree/1e3fb439420da45bd88bbc0da23425127bd5c316)

计算机配置：Dell PowerEdge T640 服务器；2 颗 Intel Xeon Silver 4214 CPU @ 2.20 GHz，x86_64 架构。系统可见内存约 1510.58 GiB；项目所在分区为 `/dev/sda2`，文件系统为 ext4。操作系统：Ubuntu 22.04.3 LTS。

编程语言：C++20。编程工具：GCC/G++ 13.1.0（Ubuntu 13.1.0-8ubuntu1~22.04）、CMake/CTest 3.22.1、Git 2.55.0、Python 3.10.12（`.venv` 虚拟环境中配置 pytest 9.2.0）。

## 1. 实验结果及分析

### 1.1 实验目标与收获

本次实验在存储管理（Lab 1）和 B+ 树索引管理（Lab 2）的基础上，完成了系统目录管理器 `SmManager` 的剩余接口和 Lab 3 要求的物理执行算子，涵盖元数据持久化、DDL 管理、单表与多表 DML 执行以及排序归并连接。插入算子由框架提供，索引扫描算子不在本次实验范围内。

在前两次实验中，我已经分别从底层建立起对数据和索引的物理认识：Lab 1 让我看到数据最终以定长记录（`RmRecord`）的形式存放在数据页的槽位中，并通过记录标识符 `Rid` 完成寻址；Lab 2 让我看到 `BPlusTree` 如何组织键值与指针，承担起 `key -> Rid -> record` 的正向加速访问。而本次实验则把焦点推进到对记录的查询与操作层面——通过 `DELETE`、`UPDATE`、`Sort`、`Join` 等算子真正消费和修改元组，并在这个过程中暴露出**反向访问**的需求：以 `DELETE` 为例，扫描算子已经拿到了待删除元组的 `Rid`，但执行器仍必须回表读取完整记录，因为各棵索引树需要按 `(key, Rid)` 精确删除索引项，仅凭物理位置 `Rid` 无法反推出该记录在不同索引上的键。

在更宏观的系统层面，实现 `open_db`、`close_db`、`drop_table`、`create_index` 和 `drop_index` 的过程，也让我进一步看清数据库目录和元数据文件 `db.meta` 中究竟保存了哪些结构信息、系统基本元数据（模式定义、索引定义等）如何被组织与使用，以及数据库启停背后对应的操作系统工作目录切换、文件描述符与缓冲池资源生命周期管理。同时，借助 `DbMeta` 的序列化与反序列化，我在真实存储引擎场景中实践了运行时目录与磁盘持久化元数据之间的双向转换，以及把磁盘文件还原为内存可执行句柄状态的完整过程，将前序实验中孤立的文件、页面和树结构真正串联成一个可运行的查询引擎。

围绕上述实践，本次实验主要解决了三个核心问题：第一，系统目录如何在进程重启后从磁盘恢复表模式、文件句柄与索引句柄；第二，物理算子如何在火山模型下逐元组读取、过滤、投影与修改记录，同时维护表与所有索引之间的一致性；第三，当单个输入元组可能对应多个输出元组时，算子如何在两次迭代调用之间保存局部状态。下表概括了本次实验的模块划分与源码位置：

| 实验模块 | 核心实现与源码位置 | 依赖的框架与前序基础 |
|---|---|---|
| 系统目录与 DDL | 数据库打开/关闭、删表、建/删索引（`src/system/sm_manager.cpp`、`sm_meta.h/.cpp`） | 框架建库/删库/建表与 JSON 序列化，Lab 1 记录文件管理、Lab 2 索引管理 |
| 查询与 DML 算子 | 顺序扫描、投影、嵌套循环连接、删除、更新（`src/execution/executor_*.h`） | 词法/语法分析、语义分析、查询计划、`Portal`、`InsertExecutor` 与结果编码 |
| 排序与归并连接 | 单键内存排序、同键分组物化、双游标枚举与残余谓词过滤（`execution_sort.h`、`executor_merge_join.h`） | `enable_sortmerge` 开关、`Planner` 计划改写、`SortPlan` 与归并键绑定 |

此外，在编码与控制流梳理中，我也定位出本次实现在性能与资源开销上的几类主要瓶颈（详见第 2 节）：查询路径方面，主要体现在顺序扫描的重复取行、页守卫重入及逐行按名查找列元数据，默认嵌套循环连接的内表重扫与早期元组拼接开销，以及受滞后投影放大影响的内存宽元组排序与高重复度连接键下界；修改与 DDL 路径方面，则表现为更新非索引列时仍全量构造新旧索引键、建索引逐条回填以及删索引时对表字段标记的全量重置重建。

### 1.2 火山模型与执行算子接口

RUCBase 的查询执行引擎采用经典的**火山模型（Volcano Model / Iterator Model）**，将逻辑查询计划映射为一棵由物理算子（Physical Operator）组成的执行树。在执行阶段，**控制流自顶向下**按需拉取（Pull-Based），**数据流自底向上**按“一次一元组（Tuple-at-a-Time）”的流水线方式传递。以第 7 组 SQL 测试中的一条连接查询为例：

```sql
SELECT student.name, grade.course, grade.score
FROM grade, student
WHERE grade.sid = student.id AND grade.score > 70.0;
```

在该查询中，单表过滤条件 `grade.score > 70.0` 仅涉及 `grade` 表，框架中的 `Planner::take_table_conditions` 通过**谓词下推（Predicate Pushdown）**将其下推至 `grade` 表的顺序扫描算子；跨表连接条件 `grade.sid = student.id` 需要两侧元组共同参与求值，由连接算子负责匹配；最上层的投影算子则依据 `SELECT` 子句的列顺序裁剪并重排字段。当服务端启用 `enable_sortmerge = true` 时，框架的 `Planner::choose_join_algorithm` 会在等值连接的两侧分别插入升序排序算子，并将连接节点改写为排序归并连接。

以 `grade` 中的元组 `(1, 'OS', 92.5)` 为例：它先在扫描阶段通过分数过滤，随后在连接阶段按 `sid = 1` 与 `student` 中的 `(1, 'Alice', 1)` 配对，形成包含两侧全部字段的临时连接元组，最终经投影算子输出 `('Alice', 'OS', 92.5)`；而同一学生的另一条 60.0 分成绩则在扫描阶段被直接过滤，不会进入上层连接算子。由此可以清晰看到三类流水线算子的分工：扫描算子决定哪些基表元组进入执行流，连接算子决定元组如何配对组合，投影算子决定最终向上层暴露哪些属性。

#### 1.2.1 算子迭代契约与 `next()` 的语义辨析

标准火山模型通常将接口定义为 `Open()`、`Next()` 和 `Close()`，其中 `Next()` 同时完成“返回当前元组”和“游标前进”两个动作。然而在阅读 `QlManager::select_from`（`src/execution/execution_manager.cpp`）的驱动循环时，我发现 RUCBase 将这两个动作显式拆分开来：

```cpp
for (executor_tree_root->begin_tuple(); !executor_tree_root->is_end(); executor_tree_root->next_tuple()) {
    auto tuple = executor_tree_root->next();
    // 根据 proj_cols 中的字段偏移与类型解码 tuple->data，写入 WireResultSet
}
```

最初我习惯把 `next()` 理解为“取出下一条并推进游标”，这在实现时很容易造成状态错位。结合 `AbstractExecutor` 的调用时序，各虚函数接口在迭代器语义上应当作如下对应：

| 算子接口 | 实际承担的迭代职责 | 等价迭代器语义 |
|---|---|---|
| `begin_tuple()` | 初始化算子状态并定位至首条有效元组（若无匹配则直接置结束态） | 定位到首元素（类似 `Open()` + 首次定位） |
| `is_end()` | 判断当前游标位置是否已超出有效结果范围 | 判断是否到达尾后位置 |
| `next()` | 读取或构造当前游标所指的元组并转移所有权给调用方 | 解引用（等价于 `current_tuple()`） |
| `next_tuple()` | 离开当前有效元组，推进游标至下一条满足条件的输出 | 迭代器递增（等价于 `advance()`） |

因此，在理解与编写算子代码时，把 `next()` 视作 `current_tuple()`、把 `next_tuple()` 视作 `advance()` 更为准确。这一接口契约直接决定了两条关键实现约束：

1. **读幂等性**：在游标未移动的情况下，连续调用 `next()` 不应破坏算子内部缓存状态。这正是 `SortExecutor::next()` 必须复制 `*records_[cursor_]` 而不能使用 `std::move` 的原因——一旦移走智能指针所有权，同一位置的二次读取就会失效；同时，`MergeJoinExecutor` 也正是依赖“先通过 `next()` 检查边界键值，再决定是否调用 `next_tuple()` 消费该元组”的机制来划分同键分组。
2. **DML 写算子、游标位置与元数据接口契约**：对于 `DELETE` 和 `UPDATE`，`Portal::start`（`src/portal/portal.cpp`）先调用 `collect_rids(scan.get())` 物化出所有待修改记录的 `Rid`，随后 `QlManager::run_dml` 仅调用一次写算子的 `next()`。因此 `DeleteExecutor` 和 `UpdateExecutor` 在单次 `next()` 调用中遍历 `rids_` 完成索引与记录修改并返回 `nullptr`。这一机制也导致了 `rid()` 的职责分化：`SeqScanExecutor::rid()` 必须维护并暴露当前匹配记录的物理 `rid_`，投影、连接、排序、删除和更新算子返回基类的 `abstract_rid_`。框架提供的 `InsertExecutor::rid()` 在插入成功后返回新记录的物理位置。此外，由于连接、排序与输出编码都会读取子算子的输出模式、元组宽度及结束状态，即使框架中未将 `ProjectionExecutor`、`NestedLoopJoinExecutor`、`SortExecutor` 和 `MergeJoinExecutor` 的 `is_end()`、`cols()` 和 `tuple_len()` 全部标为 `Todo`，也必须严格按契约实现以支持算子树任意组合。

### 1.3 系统目录、元数据管理与 DDL 实现

#### 1.3.1 数据库打开与系统目录反序列化

`SmManager` 承担数据库**系统目录（System Catalog）**与物理句柄的统一管理。以数据库 `school` 中的选课表 `enrollment(student_id INT, course_id INT, score FLOAT)` 为例（假设 `(student_id, course_id)` 上建有复合唯一索引），`SmManager` 内部协同维护三组核心成员：

| 成员 | 运行时维护的内容 | `open_db` 阶段的初始化来源 |
|---|---|---|
| `db_` | `DbMeta` 内存目录：库名、表模式（`TabMeta`）、字段布局与索引定义 | 反序列化 `db.meta` 并重建派生属性 |
| `fhs_` | 表名到记录文件句柄 `std::unique_ptr<RmFileHandle>` 的映射 | 调用 `RmManager::open_file` 打开 `enrollment` 表文件 |
| `indexes_` | 索引文件名到 `std::unique_ptr<BPlusTree>` 的映射 | 调用 `IndexManager::open_index` 打开 `enrollment_student_id_course_id.idx` |

理解 `input >> next_db` 的关键在于区分系统目录中的**基本元数据**与**派生属性**。RUCBase 通过 `nlohmann::ordered_json` 将目录以格式化 JSON 写入 `db.meta`，上述示例对应的磁盘内容如下（排版略作压缩）：

```json
{
  "database": "school",
  "tables": [{
    "name": "enrollment",
    "columns": [
      {"name": "student_id", "type": "INT", "length": 4},
      {"name": "course_id", "type": "INT", "length": 4},
      {"name": "score", "type": "FLOAT", "length": 4}
    ],
    "indexes": [
      {"columns": ["student_id", "course_id"], "unique": true}
    ]
  }]
}
```

可以看到，`db.meta` 中并未持久化 `ColMeta::tab_name`、`ColMeta::offset`、`ColMeta::index` 以及 `IndexMeta::col_tot_len`、`IndexMeta::col_num`。反序列化时，`read_table` 按字段声明顺序累加长度即可推导出各列物理偏移（0、4、8）；`read_index` 依据索引列名列表检索表字段，重新计算键总长（8 字节）与列数，并将对应表字段的 `index` 标记置为 `true`。这种**单一事实来源（Single Source of Truth）**的设计避免了冗余状态持久化后可能出现的一致性冲突。

在控制流上，`open_db` 首先校验数据库目录及 `db.meta` 是否存在，保存当前进程工作目录并切换至目标数据库目录，随后在局部临时对象 `next_db`、`next_fhs` 与 `next_indexes` 中依次完成反序列化和全部表/索引文件打开。只有当全部资源就绪后，才通过移动语义将所有权提交给 `SmManager` 成员。若中途打开文件失败，`catch` 分支会尝试关闭已打开的句柄并恢复原工作目录，清理成功后重抛原异常。由于既有 B+ 树页面已经持久化在 `.idx` 文件中，正常重启打开数据库仅需恢复文件句柄，无须重新扫描表记录建索。

#### 1.3.2 数据库关闭与资源生命周期管理

`close_db` 按照与资源依赖相反的顺序执行清理：首先调用 `flush_meta()` 将当前 `db_` 目录写回 `db.meta`；接着遍历关闭并清空 `indexes_` 中的所有 `BPlusTree` 句柄；然后遍历关闭并清空 `fhs_` 中的所有 `RmFileHandle`；最后重置 `db_ = DbMeta{}` 并通过 `fs::current_path("..")` 返回上级目录。

这里需要明确区分**存储层页面/文件关闭**与 **C++ 句柄对象析构**两个层次。以表文件为例，`RmManager::close_file` 会先将最新的 `RmFileHdr` 写回第 0 页，再调用 `buffer_pool_manager_->discard_file_pages(fd)` 将缓冲池中属于该文件描述符 `fd` 的驻留页面写回并淘汰，最后才关闭操作系统 `fd`（防止后续新开文件复用相同 `fd` 时命中旧缓存页）；此后的 `fhs_.clear()` 则负责销毁容器持有的 `std::unique_ptr`，释放内存中的句柄对象。

#### 1.3.3 索引创建、删除与删表操作

在建索与删索的异常处理和接口复用方面，`create_index` 在物理创建前先通过 `db_.get_table` 校验表存在性，检查目标列组合是否已建索（`IndexExistsError`）、列定义是否存在重复或缺失（`ColumnExistsError` / `ColumnNotFoundError`），并核对运行时句柄与磁盘文件是否已占用，例如 `basic_query_test1` 中在不存在的表或列上建索引的请求会被拒绝。`create_index` 的执行包含三个步骤：**构造目录定义**、**创建并打开索引文件**以及**全表扫描回填（Backfill）**。首先通过 `IndexMeta::make` 确定有序字段集合、复合键长度与唯一性标记；随后调用 `IndexManager::create_index` 初始化索引文件头、根页与哨兵页，再调用 `IndexManager::open_index` 获取 `BPlusTree` 句柄；最后借助 `RmScan` 遍历表中既有记录，逐条调用 `index.make_key` 编码键值并向 B+ 树插入 `(key, Rid)`。若缺少最后的回填阶段，建索引前已插入的元组将无法被新索引感知，后续插入相同键值时便会漏检唯一性冲突。

为了保证唯一索引建索失败时不残留脏状态，`create_index` 在副本 `DbMeta next_db = db_` 上预更新目录，待回填全部成功后才落盘 `db.meta` 并替换 `db_`。例如某张表已存在两条 `sid = 10` 的记录，若对其执行 `CREATE UNIQUE INDEX`，在回填第二条记录时 `insert_entry` 会抛出 `DuplicateKeyError`；异常处理路径随即关闭并移除新句柄、销毁新创建的 `.idx` 文件，原有 `db_` 保持不变，使得用户此后在同一列上创建允许重复键的普通索引仍可正常执行。

删除索引（`drop_index`）首先校验表、索引定义（`IndexNotFoundError`）与内存句柄是否存在，同时将接收 `std::vector<ColMeta>` 的重载转换为列名集合后直接委托给 `std::vector<std::string>` 版本，以共享同一套核心删索逻辑。在更新字段标记时，我最初设想直接将目标索引涉及列的 `ColMeta::index` 设为 `false`，但当同一张表同时存在 `INDEX(a, b)` 与 `INDEX(b, c)` 时，删除前者后列 `b` 仍参与后者。因此实现采取先从 `next_tab.indexes` 移除目标定义、清空表上所有列的 `index` 标记，再遍历剩余索引重新置位（得到 `a = false, b = true, c = true`），从而保证内存状态与重启反序列化时的推导规则完全一致。删除整张表（`drop_table`）则先校验表与记录文件句柄存在性（缺失时抛出 `TableNotFoundError` 或 `InternalError`），再依次关闭并销毁该表关联的所有索引文件及句柄，接着关闭并销毁记录文件，最后从 `db_.tabs_` 移除表元数据并刷盘。

### 1.4 顺序扫描与投影算子

#### 1.4.1 基于槽位位图的顺序扫描与谓词求值

`SeqScanExecutor` 在 Lab 1 实现的 `RmScan` 之上叠加单表合取谓词过滤。构造 `RmScan(fh_)` 时，扫描器已在内部沿数据页位图（Bitmap）定位到第一条已占用槽位。因此 `SeqScanExecutor::begin_tuple()` 直接调用 `find_next_match()` 检验当前位置，而 `next_tuple()` 则先调用一次 `scan_->next()` 离开已消费元组，再进入 `find_next_match()`。这一顺序差异保证了首条记录不会被跳过，也不会在推进时重复命中当前位置。以年龄序列 `[18, 21, 19, 22]` 和选择谓词 `age >= 20` 为例：`begin_tuple()` 跳过 18 并停在 21（此后多次调用 `next()` 均返回 21）；`next_tuple()` 先离开 21，再跳过 19 停在 22；扫描耗尽时将 `rid_` 重置为无效值，`is_end()` 依据 `!scan_ || scan_->is_end()` 返回结束状态。

谓词求值函数 `matches` 要求 `fed_conds_` 中的所有 `Condition` 同时成立：当右操作数为常量（`is_rhs_val`）时，直接读取语义分析器预先编码好的 `rhs_val.raw` 缓冲区；当右操作数为同表另一列（如 `WHERE score > average_score`）时，则按右列元数据偏移从当前记录中定位数据。在底层字段比较 `compare_fields` 中，存在两项关键的内存表示细节：

1. **对齐安全（Alignment Safety）**：记录内部的字段按紧凑定长布局连续存放（例如 `CHAR(5)` 后紧跟的 `INT` 位于字节偏移 5），直接对字节地址强转为 `int*` 或 `float*` 并解引用会触发未对齐内存访问（Unaligned Memory Access）。实现通过 `std::memcpy` 将数据拷贝至栈上具有自然对齐的局部变量后再比较，从而消除未定义行为。
2. **零填充定长字符串处理**：`CHAR(n)` 字段在定长槽位中以 `'\0'` 填充尾部。比较时使用 `std::string_view` 先将视口限制在字段声明长度内，再按首个 `'\0'` 位置截断有效前缀，以兼容不同声明长度的字符串字段或常量比较。

#### 1.4.2 行存布局下的投影映射与字段重排

由于 RUCBase 采用行式存储（Row-Oriented Storage）并遵循一次一元组迭代模型，投影算子 `ProjectionExecutor` 的操作粒度是“子算子当前指向的单条元组”，而非列存引擎中的整列抽取。构造函数只需预先计算输入模式 `prev_->cols()` 到输出模式 `cols_` 的偏移映射关系 `sel_idxs_`，后续每条元组即可复用同一份映射元数据。

以表模式 `(id INT, age INT, name CHAR(8), score FLOAT)` 执行 `SELECT score, age FROM student` 为例，输入元组长度为 20 字节，输出元组长度为 8 字节，`sel_idxs_ = {3, 1}`，具体映射如下：

| 输出字段 | 输入列下标 | 输入缓冲区偏移 | 输出缓冲区偏移 | 拷贝长度 |
|---|---:|---:|---:|---:|
| `score` | 3 | `src + 16` | `dst + 0` | 4 bytes |
| `age` | 1 | `src + 4` | `dst + 4` | 4 bytes |

```cpp
const auto& src_col = prev_cols[sel_idxs_[i]];
const auto& dst_col = cols_[i];
std::memcpy(dst->data + dst_col.offset,
            src->data + src_col.offset,
            src_col.len);
```

输入模式由子算子通过 `prev_->cols()` 提供，投影算子在构造时确定输出模式 `cols_`。每次读取当前元组时，`next()` 分配目标缓冲区 `dst`，按映射复制所选字段。投影算子因此能够同时完成列的裁剪与重排，而游标推进与结束判断则完全透传给子算子 `prev_`。

### 1.5 DML 算子的索引维护与唯一性约束

#### 1.5.1 记录布局到复合索引键的编码映射

在结构上，`IndexMeta::encode_key` / `make_key` 与投影算子的工作方式高度一致：二者均按目标列元数据在原记录中的 `offset` 和 `len` 读取字节片段，再按目标序列连续写入新缓冲区；区别仅在于投影的列序由查询的 `SELECT` 列表决定，而索引键的列序由 `IndexMeta::cols` 定义。继续沿用上一节的元组布局，假设 `Rid{3, 5}` 存放元组 `(1001, 20, 'Alice', 95.0)`，三类索引提取出的逻辑键如下表所示：

| 索引定义 | 提取的原始记录字节区间 | 逻辑键 | 叶子项记录位置 |
|---|---|---|---|
| `INDEX(id)` | `[0, 4)` | `1001` | `(3, 5)` |
| `INDEX(age)` | `[4, 8)` | `20` | `(3, 5)` |
| `INDEX(age, score)` | `[4, 8)` 与 `[16, 20)` | `(20, 95.0)` | `(3, 5)` |

即使 `age` 与 `score` 在表记录中被 `name` 隔开，它们在复合索引键中仍是紧凑拼接的；`BPlusTree` 则依赖索引文件头中的 `column_types_` 与 `column_lengths_` 按列解析并保持字典序。这也解释了 1.1 节所述的问题：执行删除或更新时，必须先依据 `Rid` 回表读出完整记录，再对表上的每条 `IndexMeta` 调用 `make_key`，才能获取全部索引树所需的键值。

#### 1.5.2 删除操作中的 `(key, Rid)` 精确匹配

在非唯一辅助索引中，同一个键可能对应多条不同记录（例如多个年龄均为 20 岁的学生），仅凭键值无法定位待删除的索引项。因此 `DeleteExecutor::next()` 针对 `rids_` 中的每个 `Rid` 执行以下流程：先调用 `fh_->get_record` 读取原记录，再遍历 `tab_.indexes`，利用旧记录编码出每个索引对应的键并调用 `ih->delete_entry(key.data(), rid, txn)`，将所属 `(key, Rid)` 精确移除；全部索引维护完成后，再调用 `fh_->delete_record(rid, context_)` 删除表记录。无论 `WHERE` 条件引用了哪一列，表上的全部索引都必须同步更新。

#### 1.5.3 更新操作中的唯一约束预检与一致性保证

对于定长记录的原地更新（`Rid` 保持不变），`UpdateExecutor::next()` 先拷贝原记录生成 `RmRecord new_rec(*old_rec)`，再按 `set_clauses_` 逐项校验类型、补齐 `val.raw` 编码并覆写对应偏移处的字节。随后遍历表上的所有索引并分别生成 `old_key` 与 `new_key`：若 `old_key == new_key`，说明本次修改未改变该索引键（例如将唯一键更新为自身原值），直接跳过以避免无谓修改与误判冲突。

当一条表上存在多个唯一索引时，**唯一性冲突的检测时机**决定了失败后能否保持索引一致性。以第 6 组 SQL 测试 `basic_query_test6.sql` 中的 `pair(a, b, c)` 表为例（`a`、`b` 分别建有唯一索引），更新前表中已有 `(1, 1, 'x')`、`(2, 5, 'y')`、`(3, 6, 'z')`，随后执行：

```sql
UPDATE pair SET a = 7, b = 1 WHERE c = 'y';
```

若采取“检查完一棵树立即写入”的顺序，第二棵树（索引 `b`）虽然仍能检测到 `1` 与 `(1, 1, 'x')` 冲突，但第一棵树（索引 `a`）此时已将旧键 `2` 替换为新键 `7`。为此，我在 `UpdateExecutor` 中引入局部暂存结构 `std::vector<IndexChange> changes`（记录树句柄、旧键与新键），将更新拆分为“全部校验”与“统一提交”两个阶段：

| 执行阶段 | 唯一索引 `a` 的状态 | 唯一索引 `b` 的状态 | 该行与索引的可见状态 |
|---|---|---|---|
| 构造更新副本 | `old_key = 2`, `new_key = 7` | `old_key = 5`, `new_key = 1` | 表记录与两条索引仍保持原状 |
| 预检第一个索引 | `7` 未被占用，写入 `changes` 暂存 | 尚未检查 | 均未发生物理写入 |
| 预检第二个索引 | 尚未写入 `7` | `get_value` 查询键 `1` 命中 `existing_rid != rid`，触发冲突并抛出 `DuplicateKeyError` | 原记录 `(2, 5, 'y')` 及旧索引项 `a=2`、`b=5` 完整保留 |

该测试用例在冲突发生后紧接着尝试插入 `(7, 20, 'w')`（应成功）、`(2, 21, 'w')`（应失败）和 `(22, 5, 'w')`（应失败）：前者验证新键 `7` 未提前泄露到索引 `a`，后两者验证旧键 `2` 与 `5` 仍然受到唯一性保护。仅检查表记录无法覆盖索引残留问题，这一组对照测试恰恰验证了预检机制的有效性。

与框架提供的 `InsertExecutor`（先插记录再逐棵写索引，遇异常时逆序撤销已写索引并删记录）相比，更新操作本来就持有旧记录与旧索引项，采用预检后提交可以避免冲突时的撤销恢复开销。在 Lab 3 无并发修改的条件下，预检发现唯一键冲突时，**发生冲突的当前行**及其全部索引项保持原状。该机制不保证多行 `UPDATE` 的语句级原子性，也不保证写入过程中发生 I/O 故障时的数据一致性。

### 1.6 连接算子与排序算子实现

#### 1.6.1 嵌套循环连接（Nested-Loop Join）的状态维护与模式拼接

在命令式编程中，嵌套循环连接对应两重遍历；而在火山模型下，`find_next_match()` 一旦找到满足条件的元组对就必须暂停返回，待上层拉取后再从断点恢复。`NestedLoopJoinExecutor` 通过左右子算子 `left_` 与 `right_` 各自的迭代器游标天然保存外层与内层循环的进度：

- `begin_tuple()` 同时初始化左右子算子，若任一侧为空则直接将 `is_end_` 置为 `true` 返回，否则进入 `find_next_match()` 定位第一对匹配元组。
- `find_next_match()` 在外层驱动表 `left_` 未结束时，持续在内层被驱动表 `right_` 中检查 `matches()`；若当前右表遍历耗尽，则推动 `left_->next_tuple()`，并在 `left_` 未结束时调用 `right_->begin_tuple()` 重扫右表；全部组合检查完毕后置 `is_end_ = true`。
- `next_tuple()` 先调用一次 `right_->next_tuple()` 越过当前已输出组合，再调用 `find_next_match()`，避免在游标未移动时反复命中同一对记录。

- `matches()` 负责评估当前左右元组对是否满足所有连接条件：当 `fed_conds_` 为空时直接返回 `true`（即退化为笛卡尔积，如 `basic_query_test5.sql` 中的 `select * from student, grade;`）；非空时则与 `SeqScanExecutor` 一样支持右侧为列或常量的比较，并沿用 `std::memcpy` 对齐读取和 `'\0'` 截断的 `std::string_view` 字符串比较逻辑。

在算子树组织与输出模式设计上，RUCBase 规定多表连接默认以**右深连接树（Right-Deep Join Tree）**连接算子作为右孩子组织（例如 `A ⋈ (B ⋈ C)`）。得益于 `NestedLoopJoinExecutor` 完整实现了 `begin_tuple()`、`next_tuple()`、`is_end()`、`cols()` 与 `tuple_len()` 接口，外层循环在推动左表前进后可直接调用 `right_->begin_tuple()` 重置内层连接子树，也能将其输出无缝送入上层 `ProjectionExecutor` 或 `SortExecutor`。构造函数将左右子算子的字段模式拼入 `cols_`，其中对 `right_` 的每个字段拷贝后叠加偏移增量 `left_->tuple_len()`，而不会原地修改 `right_->cols()`，从而确保每个算子始终能够独立、正确地解释自身输出的记录缓冲区；`next()` 则将左右子算子当前元组按序拼接为长度为 `len_` 的新 `RmRecord`。

#### 1.6.2 内存排序（In-Memory Sort）与阻塞算子行为

`SortExecutor` 既用于处理 SQL `ORDER BY`，也用于为排序归并连接准备有序输入流。从执行特征上看，排序属于典型的**阻塞算子（Blocking Operator / Pipeline-Breaker）**：只要子算子尚有一条记录未输出，就不能确定全局极值，因而无法启动流式输出。

实现将全量收集与排序集中在 `begin_tuple()` 中：先重置 `records_` 与游标 `cursor_ = 0`，单遍扫描并收集子算子的全部输出至 `std::vector<std::unique_ptr<RmRecord>> records_`，再调用 `std::sort` 对智能指针容器重排。比较器依据 `sort_col_.offset` 定位排序列，复用 Lab 2 中的类型感知比较函数 `compare_index_key`（由于同一算子输出的所有元组共享相同的列长度 `sort_col_.len`，因此可安全复用该函数处理 `INT`、`FLOAT` 和 `CHAR(n)` 三种类型），升序取 `cmp < 0`、降序取 `cmp > 0`，满足严格弱序要求。排序仅调整指针顺序而不改动记录内部字节布局，故 `cols()` 与 `tuple_len()` 可直接透传给 `prev_`；后续 `next_tuple()` 只需递增 `cursor_`，`next()` 按 `1.2.1` 节所述复制返回 `*records_[cursor_]`，确保读取操作幂等。

#### 1.6.3 排序归并连接（Sort-Merge Join）的同键分组与双游标状态机

当开启 `enable_sortmerge = true` 且连接条件包含列间等值比较时，`Planner::choose_join_algorithm` 自底向上递归改写连接树，将符合条件的连接节点中首个列间等值条件移至 `conds_` 首位，并在左右子算子上分别包裹升序 `SortPlan`。`MergeJoinExecutor` 的构造函数将首个条件保存为 `merge_cond_`，绑定两侧归并键，并将其余条件存入 `residual_conds_`（残余谓词）。在三表连接等嵌套场景（如 `basic_query_test7.sql` 第 35 行）下，外层 `MergeJoinExecutor` 的右侧输入即为 `Sort(MergeJoin(Sort(...), Sort(...)))`，各层算子仍只需各自扫描左右孩子一次。

由于两侧输入已按连接键升序排列，当左键小于右键时，当前左元组不可能与当前或后续任何右元组匹配，可直接推进 `left_`；右键较小时同理推进 `right_`。实现的核心难点在于**双方连接键相等时的多对多匹配**：假设左、右两侧连续出现 $a$ 条与 $b$ 条相同键值的元组，则会产生 $a \times b$ 个候选组合。由于火山模型中的子算子仅支持单向向前迭代，读完右侧等价组后其游标已落入下一分组，无法像内存数组那样回退下标。为此，我在 `MergeJoinExecutor` 中采用**局部同键分组物化（Value-Group Buffering）**配合组内双游标的状态机设计：

| 状态成员 | 维护职责 | 语义说明 |
|---|---|---|
| `left_`、`right_` | 底层有序输入流游标 | 指向下一组尚未入组的边界元组，或处于 `is_end()` 状态 |
| `left_group_`、`right_group_` | 当前同键等价类缓存 | 物化存放当前连接键相等的两组连续记录 |
| `left_idx_`、`right_idx_` | 组内笛卡尔积枚举游标 | 标记当前待检查或待输出的 `(left_group_[left_idx_], right_group_[right_idx_])` |
| `is_end_` | 算子全局结束标志 | 仅当当前分组耗尽且 `load_next_group()` 无法再找到匹配组时置 `true` |

以有序输入键序列 $L = [1, 2, 2, 4, 5]$ 和 $R = [2, 2, 2, 3, 4]$ 为例（假设无残余谓词），状态迁移过程如下：

| 执行阶段 | 缓存的左组 `left_group_` | 缓存的右组 `right_group_` | 左右输入游标所指键 | 本组可输出行数 |
|---|---|---|---|---:|
| 跳过左键 1，收集键 2 | `[2, 2]` | `[2, 2, 2]` | 4，3 | 6 |
| 消费键 2 分组，跳过右键 3，收集键 4 | `[4]` | `[4]` | 5，`END` | 1 |
| 消费键 4 分组，尝试加载下一组 | 空 | 空 | 5，`END` | 0（置 `is_end_ = true`） |

在边界处理上，以下三点直接关系到连接语义与算法正确性：

1. **边界元组不可预消费**：在 `load_next_group()` 收集同键记录时，一旦子算子 `next()` 读到不同键值便必须立即 `break`，将该新键值保留在子算子当前游标处供下一轮比较，绝不可多调用一次 `next_tuple()`。
2. **结束条件与缓存排空顺序**：收集完最后一组（例如上例中的键 `4`）时，`right_` 游标已经到达 `is_end()`，但 `left_group_` 与 `right_group_` 中仍存有未输出组合。若将算子终止条件误写为 `left_->is_end() || right_->is_end()`，便会丢失最后一组匹配结果；正确做法是在 `find_next_match()` 中先排空当前组的全部组合，再在 `load_next_group()` 返回 `false` 时置 `is_end_ = true`。
3. **跨列宽字符串归并键比较**：与单表 `SortExecutor` 不同，归并连接的左右连接列可能来自两张表的不同定长字符串类型（如 `CHAR(8)` 与 `CHAR(16)`），而 Lab 2 的 `compare_index_key` 在处理 `TYPE_STRING` 时要求两操作数长度相同（直接执行 `memcmp`）。为此 `MergeJoinExecutor::compare_keys` 专门分离 `TYPE_STRING` 分支，使用 `std::string_view` 截取首 `'\0'` 前的有效前缀进行字典序比较，而 `INT` 与 `FLOAT` 类型继续复用 `compare_index_key`，从而保证了归并连接与嵌套循环连接在跨宽度字符串列上的判等一致性。

在组内枚举阶段，`advance_pair()` 先递增 `right_idx_`，右组耗尽后归零并递增 `left_idx_`；`find_next_match()` 对当前组合逐项检验 `matches_residual()`，不满足残余谓词则继续推进，整组耗尽后再调用 `load_next_group()`。例如两同键分组的附带评分分别为 `[80, 95]` 与 `[70, 85, 90]`、残余条件为 `l.score > r.score` 时，6 个候选组合中仅输出 `(0, 0)`、`(1, 0)`、`(1, 1)`、`(1, 2)` 四对。由于组内连接键恒相等且各组按键升序依次加载，归并连接输出自然满足按连接键非递减排列。

#### 1.6.4 多对多连接与多重集语义验证

第 7 组 SQL 测试中的第三条查询故意将学生表的班号 `student.class` 与成绩表的学号 `grade.sid` 进行等值连接，两侧均出现重复键，非常适合检验多对多归并语义：

```sql
SELECT * FROM student, grade WHERE student.class = grade.sid;
```

按连接键统计两侧匹配记录如下：

| 连接键 | `student` 匹配行 | `grade` 匹配课程 | 应输出元组数 |
|---:|---|---|---:|
| 1 | Alice、Bob | OS、DB、AI | $2 \times 3 = 6$ |
| 2 | Carol、Dave | DB、OS | $2 \times 2 = 4$ |
| 3 | Erin | DB、OS | $1 \times 2 = 2$ |
| 6 | 无 | AI | 0 |

合计输出 12 条元组，与 `basic_query_answer7.typed.jsonl` 中的参考结果完全一致。在实现中若遇到键相等便简单令两侧各前进一步，会遗漏同一等价类下的交叉配对；若对结果去重，则可能破坏未指定 `DISTINCT` 的 SQL 查询的**多重集语义（Multiset / Bag Semantics）**。因此，物理连接算法从嵌套循环切换为排序归并后，首要不变量是保持输出多重集与每个结果元组的重数完全一致，其次才是保证连接键非递减序和各子算子的单遍扫描约束。

### 1.7 运行结果与测试验证

#### 1.7.1 单元测试与黑盒测试结果

在完成上述模块实现并配置好测试环境后，于 `~/proj/rucbase-lab` 目录执行 `ctest --preset lab3 --output-on-failure`，最终 **6 项 CTest 测试目标全部通过（6/6），0 项失败，总耗时 3.15 秒**，如图 1 所示。

![Lab 3 测试终端运行结果](./lab6-terminal-output.png)

*图 1　虚拟环境配置、构建与 Lab 3 全量 CTest 运行结果（本次实验终端截图）*

各 CTest 测试目标的运行明细如下：

| CTest 测试目标 | 验证范围与用例数 | 运行结果 | 耗时 |
|---|---|---|---:|
| `lab3_sort_executor_test` | 排序算子单元测试（5 项：升降序、重复值、浮点/字符串非首列、空/单行、500 行随机输入） | Passed | 0.03 s |
| `lab3_merge_join_test` | 归并连接算子单元测试（8 项：一对一/一对多/多对多、首尾分组、空输入、浮点/字符串键、残余谓词、30 轮随机输入与单遍扫描校验） | Passed | 0.11 s |
| `framework_query_planning_test` | 查询语义分析、谓词下推、索引选择与执行计划生成测试（33 项） | Passed | 0.02 s |
| `blackbox_pytest_dependency` | 验证 CMake 绑定的 Python 解释器可正确导入 `pytest` | Passed | 0.17 s |
| `lab3_query_blackbox_test` | 通过 `blackbox_query_client` 端到端运行 `basic_query_test1`–`7` 并核对带类型参考答案 | Passed | 2.25 s |
| `lab3_regress_blackbox_test` | 通过 `blackbox_regress_client` 执行 `basic_query_test1` 回归校验 | Passed | 0.56 s |

按照实验任务书及指导文档（`docs/RUCBase-Lab3[查询执行].md`）中的 9 项计分测试点汇总，`lab3_query_blackbox_test` 通过 pytest 参数化执行 `src/test/query/query_sql/` 下的 7 组 SQL 用例（亦可通过 `src/test/query/query_unit_test.py` 单独拉起对应 pytest 用例），与 2 项算子单元测试共同覆盖全部 100 分测试要求：

| 计分测试点 | 对应实验内容与主要验证范围 | 分值 | 运行入口 / 所属测试目标 | 结果 |
|---|---|---:|---|---|
| `basic_query_test1` | 表与索引的创建、删除及非法 DDL 错误路径 | 20 | `lab3_query_blackbox_test` / `lab3_regress_blackbox_test` | 通过 |
| `basic_query_test2` | 单表插入、带谓词顺序扫描查询及非法列名报错 | 10 | `lab3_query_blackbox_test` | 通过 |
| `basic_query_test3` | 单表记录更新与条件查询校验 | 10 | `lab3_query_blackbox_test` | 通过 |
| `basic_query_test4` | 单表记录删除与条件查询校验 | 10 | `lab3_query_blackbox_test` | 通过 |
| `basic_query_test5` | 笛卡尔积、多表嵌套循环连接与投影 | 20 | `lab3_query_blackbox_test` | 通过 |
| `basic_query_test6` | 唯一索引冲突、已有数据回填、复合唯一键及多索引一致性 | 10 | `lab3_query_blackbox_test` | 通过 |
| `lab3_sort_executor_test` | 排序算子内存排序、升降序与单遍扫描校验 | 5 | `lab3_sort_executor_test` | 通过 |
| `lab3_merge_join_test` | 归并连接算子重复键分组、残余谓词、有序性与单遍扫描校验 | 10 | `lab3_merge_join_test` | 通过 |
| `basic_query_test7` | `enable_sortmerge` 开关、多对多连接、三表连接、空表、不同键类型与残余谓词 | 5 | `lab3_query_blackbox_test` | 通过 |

对照参考答案文件核验关键用例输出：在 `basic_query_answer6.typed.jsonl` 中，冲突更新测试后 `pair` 表最终保留 `(1, 1, 'x')`、`(2, 5, 'y')`、`(3, 6, 'z')` 与 `(7, 20, 'w')`，与 1.5.3 节中“预检发现冲突后拒绝更新”的推演一致；在 `basic_query_answer7.typed.jsonl` 中，前三条连接查询的结果行数分别为 7 行、5 行和 12 行（第 1 条按学号匹配，跳过无对应学生的 `sid = 6`；第 2 条进一步排除了 60.0 与 66.0 两行低分记录；第 3 条按班号连接产生 1.6.4 节推导的 12 行），黑盒测试的实际输出在上述用例范围内与参考答案一致。

#### 1.7.2 测试环境配置与调试验证过程

在初次运行全量测试时，前三项 C++ 测试顺利通过，但黑盒测试在 `blackbox_pytest_dependency` 阶段报出 `ModuleNotFoundError: No module named 'pytest'`。查阅 `src/test/CMakeLists.txt` 后确认，CTest 会使用 CMake 配置阶段探测到的 `Python3_EXECUTABLE` 来拉起 pytest 进程。为此，我在仓库内创建隔离的 Python 虚拟环境 `.venv`，安装 pytest 后将该解释器路径显式传入 CMake 重新配置，并补齐 `SeqScanExecutor` 与 `ProjectionExecutor` 的剩余逻辑后完成构建与全量验证：

```bash
python3 -m venv .venv
source .venv/bin/activate
python -m pip install pytest
cmake --preset debug -DPython3_EXECUTABLE="$PWD/.venv/bin/python"
cmake --build build/debug -j 8
ctest --preset lab3 --output-on-failure
```

在调试顺序上，还有一个值得记录的机制现象：在 `SeqScanExecutor` 与 `ProjectionExecutor` 尚未最终补齐前，`lab3_sort_executor_test` 和 `lab3_merge_join_test` 就已经全部通过。查阅 `src/test/execution/` 中的测试源码可知，这两个 GoogleTest 套件均通过 `MockExecutor` 直接向算子提供内存构造的输入元组，绕开了底层的记录文件与页面扫描；其中 `merge_join_test.cpp` 通过双重循环计算参考多重集、断言输出按连接键非递减有序，并检查左右孩子的 `begin_calls() == 1`（包含 30 轮随机输入测试）。这种“单元测试隔离验证算子算法不变量 + 黑盒测试端到端验证 SQL 全链路执行与 Wire 输出编码”的分层验证方式，有效提高了定位问题的效率。

## 2. 可能存在的性能瓶颈分析

评估查询执行路径的性能瓶颈，应优先考察**候选数据量放大**（低选择率查询却扫描全表或枚举全部行对），其次考察全表处理路径中的**重复取页、逐行元数据查找与中间元组拷贝**开销。以下数值由当前实现的控制流和假设的数据规模推算，未进行专项性能实测。

### 2.1 顺序扫描的重复取行、逐行谓词定位与页守卫重入

在编写 `SeqScanExecutor`（`src/execution/executor_seq_scan.h`）的 `find_next_match()`、`matches()` 与 `next()` 时，最先暴露出同一条记录被反复读取与列元数据被逐行检索的问题；继续向下追踪到底层 `RmScan`（`src/record/rm_scan.cpp`）与 `RmFileHandle`（`src/record/rm_file_handle.cpp`），还可以看到页守卫在单页内重复获取的放大开销：

1. **重复取行与页守卫重入**：`SeqScanExecutor::find_next_match()` 为检验 `WHERE` 谓词会调用一次 `fh_->get_record(rid_, context_)`；记录通过过滤后，上层调用 `SeqScanExecutor::next()` 取行时又会再次调用 `fh_->get_record()`。底层 `RmScan` 使用局部页守卫，定位到有效槽位后即释放守卫。设完整扫描经过 $P$ 个数据页（包括空数据页，不含文件头页），共有 $N$ 条有效记录，其中 $K$ 条满足谓词，上层对每条命中记录读取一次。
   - 无谓词时：`find_next_match()` 不调用 `get_record()`，仅上层取行读取 $K$ 次；
   - 带谓词时：`get_record()` 被调用 $N + K$ 次，每次取页一次。`RmScan` 首次访问各数据页共取页 $P$ 次，从每条有效记录向后推进时还需重新获取当前页，共取页 $N$ 次。两者合计产生 **$P + 2N + K$ 次 `fetch_page_guard()`**。即使命中数为 $0$（$K = 0$），$P + 2N$ 次取页守卫与 $N$ 次整行拷贝仍全部发生。

   逻辑取页次数不等于物理磁盘 I/O 次数。即使页面已驻留在缓冲池中，获取和释放页守卫仍涉及页表查找与 pin/unpin 操作。`RmScan` 检查槽位位图时无需复制整行，`get_record()` 则还要分配记录缓冲区并复制整行。在当前 `SeqScanExecutor` 中，至少可先缓存通过谓词的 `RmRecord` 副本直至 `next_tuple()`，直接省去命中行的第二次 `get_record()`。

2. **逐行按名查找列元数据与冗余条件副本**：与 `ProjectionExecutor` 在构造函数中预计算 `sel_idxs_` 不同，`SeqScanExecutor::matches()` 每检查一行都要调用 `AbstractExecutor::get_col()`，按表名和列名线性扫描 `cols_` 向量（若谓词两侧均为列，还要额外查找右列）；这一问题在 `NestedLoopJoinExecutor::matches()` 与 `MergeJoinExecutor::matches_residual()` 中同样存在，且搜索范围扩大为拼接后的双表列集合。以 100 列宽表筛选最后一列、扫描 100 万行为例，单个常量谓词就要比较约 $10^8$ 个 `ColMeta` 项。在 `executor_seq_scan.h` 注释所记录当前实现中 `conds_` 与 `fed_conds_` 同时保存了两份相同的条件向量，后续也可合并收敛以减少构造拷贝。

### 2.2 默认嵌套循环连接的内表重扫、早期拼接与改进路径

系统默认关闭 `enable_sortmerge`，因此常规连接均走 `NestedLoopJoinExecutor`（`src/execution/executor_nestedloop_join.h`）。编写其迭代与匹配逻辑时可以直接看到两重放大开销：每换一条左表记录，内表就调用 `right_->begin_tuple()` 从头扫描；且 `matches()` 直接调用 `next()` 构造拼接后的完整候选元组后再求值谓词，命中后上层 `ProjectionExecutor::next()` 又会再度调用一次 `next()` 获取同一拼接结果。设左右两侧均为无过滤的顺序扫描，分别有 $N$、$M$ 行（均非空），按单一整型键等值连接并向上层输出 $K$ 行，各步逻辑调用次数如下（以两表各 $10^4$ 行、键唯一且一一对应即 $K = 10^4$ 为例）：

| 一次完整查询中的操作 | 逻辑调用次数 | 两表各 1 万行且键一一对应时的次数 |
|---|---:|---:|
| 右侧 `begin_tuple()`（重扫内表） | $N$ | 10,000 |
| `matches()` 检查候选行对 | $NM$ | 100,000,000 |
| `NestedLoopJoinExecutor::next()` 拼接左右记录 | $NM + K$ | 100,010,000 |
| 两侧顺序扫描合计 `get_record()` | $2(NM + K)$ | 200,020,000 |

上述计数体现了**早期元组拼接（Early Tuple Materialization）**的放大效应。当前版本的基表记录长度上限为 512 字节（`RM_MAX_RECORD_SIZE`）。若两表各 $10^4$ 行且每行宽度为 500 字节，仅 `matches()` 阶段将全部 $10^8$ 个候选组合复制到拼接缓冲区的累计字节数就达：

$$
10^4 \times 10^4 \times (500 + 500) = 10^{11}\ \text{bytes} = 100\ \text{GB}.
$$

这一数值只统计候选元组拼接时的累计复制量，不代表峰值内存或磁盘流量。若保持两表规模和行宽不变，将匹配行数改为 $K = 100$，连接算子交付给上层的元组数据合计仅 $100 \times (500 + 500) = 100{,}000$ 字节。

针对上述问题存在两层优化方向：其一是在算子内部实施**推迟元组物化（Deferred Tuple Materialization）**，构造阶段将谓词操作数预先绑定至左/右子算子的局部偏移，求值阶段直接访问左右缓冲（NLJ 还可在内层扫描周期内缓存当前外层记录，避免重复调用 `left_->next()`），仅在命中且上层拉取 `next()` 时拼接输出（`MergeJoinExecutor::matches_residual()` 同理）；其二是一个或许可行的算法选择优化：当内表在连接键上建有索引时将外表当前键绑定到内表索引扫描，无索引且满足稳定复用、键类型受支持及内存预算条件时，可在首轮扫描时缓存右表记录并按等值连接键构建哈希表，后续仅探测对应桶位（超预算则回退嵌套循环）。

### 2.3 更新非索引列时的全量键构造开销

在实现 `UpdateExecutor::next()`（`src/execution/executor_update.h`）时，每处理一条待更新记录都要遍历 `tab_.indexes`，先分别调用 `index.make_key(old_rec->data)` 和 `index.make_key(new_rec.data)` 分配字节向量并拷贝全部索引列数据，之后才通过 `if (old_key == new_key) continue;` 跳过未改变的索引。

假设一张表建有 5 个索引，一次批量更新修改了 1 万条记录的某个非索引列，则当前实现会执行 $10{,}000 \times 5 \times 2 = 100{,}000$ 次 `make_key()` 内存分配与字段复制，而实际产生的 B+ 树增删操作数为 0；复合键越宽、单行构造复制成本越高。虽然 `old_key == new_key` 的比较已经省去了后续的树查找与删除插入，但键构造本身的 CPU 与内存分配开销仍然发生。可在算子初始化阶段先根据 `set_clauses_` 涉及的列集合过滤出真正受影响的索引，再对保留下来的索引直接比较对应字段在旧记录与新记录中的原始字节，确认发生变更后再编码完整键并复用键缓冲区，从而在批量更新状态或备注等非索引列时消除绝大部分无效构造开销。

### 2.4 内存排序与排序归并连接的全量缓存、投影滞后及高重复键下界

在实现 `SortExecutor::begin_tuple()`（`src/execution/execution_sort.h`）和 `MergeJoinExecutor`（`src/execution/executor_merge_join.h`）时，除了算子自身的全量缓存与倾斜输入下界外，结合框架的计划结构还能看到投影滞后对内存占用的放大：

1. **阻塞缓存与投影滞后导致的宽元组排序**：`SortExecutor::begin_tuple()` 必须先将子算子的全部输出收集至 `records_` 后才能执行 `std::sort`。同时，框架中的 `Planner::plan_select()` 先在 `physical_optimization()` 中生成 `SortPlan`，随后才在外层包裹 `ProjectionPlan`；开启归并连接时，`choose_join_algorithm()` 也会直接对底层扫描包裹 `SortPlan`。这意味着即使查询最终只输出单个窄列，`SortExecutor` 仍先把完整宽元组全部缓存在内存中排序，到最后阶段才由投影算子裁剪。若输入为 10 万条基表记录，每条 500 字节，仅原始记录缓冲区就占约 50 MB（尚不含 `RmRecord` 头、指针数组及堆分配器开销）。
2. **高重复度连接键的计算下界**：设左右输入行数分别为 $N$ 和 $M$，连接键 $k$ 在两侧的频数分别为 $a_k$ 和 $b_k$，令 $C = \sum_k a_k b_k$ 表示归并键相等的候选对总数。将单次键比较与常数个残余谓词检验视作 $O(1)$ 开销，当前排序归并连接的时间复杂度为：

   $$
   O(N \log N + M \log M) + O(N + M + C).
   $$

   若输入本身已有序且计划器可**省略冗余排序**，开销将收敛为后一项。然而在极端数据倾斜下（例如全部记录的连接键相同），$C$ 退化为 $NM$：即使残余谓词筛掉绝大部分结果，归并阶段仍须逐一检验全部 $NM$ 对候选组合；而在无残余谓词时，输出基数本身已达到 $\Omega(NM)$，因此“每个输入流单遍扫描”并不等价于总时间复杂度为线性。
3. **内存预算与外部扩展**：空间上，两侧 `SortExecutor` 缓存全部 $N + M$ 条输入，`MergeJoinExecutor` 的同键分组缓存峰值空间正比于 $\max_k (a_k + b_k)$（组内枚举仅维护 `left_idx_` 和 `right_idx_` 按需生成输出，避免了预物化 $a_k b_k$ 条结果）。当数据规模超过内存预算时，需引入**投影下推**先缩窄元组宽度、将 `SortExecutor` 扩展为**外部归并排序（External Merge Sort）**，并对超大等价类分组引入临时落盘机制。

### 2.5 索引回填时的逐条插入与自底向上批量加载优化

在 `src/system/sm_manager.cpp` 中实现 `create_index` 时观察到每一步都 insert 一下可能影响性能：当前 `create_index` 采用“全表顺序扫描 + 自顶向下逐条调用 `insert_entry`”的回填路径。该方式直接复用 B+ 树的查找、页分裂和唯一性校验逻辑，且便于在触发 `DuplicateKeyError` 时清理回滚；但当表数据规模较大且物理存储顺序与索引键序不一致时，每条记录都需经历从根至叶的树遍历，引发大量随机页访问与频繁的结点分裂，同时随机插入形成的叶页平均填充率通常偏低。

针对大规模已有数据建索，标准工程优化是**自底向上批量加载（Bottom-Up Bulk Loading）**：先顺序扫描收集全部 `(key, Rid)` 对，按复合索引键比较规则完成外部排序（顺带在线性扫描阶段对相邻元素完成 `UNIQUE` 重复键校验），再按设定的填充因子（Fill Factor）顺序装满叶节点并串联双向叶链，最后自底向上逐层构建内部导航节点直至根节点。该方案能够显著减少随机页访存与页面分裂次数，但需要额外的排序缓冲区与专用建树逻辑。后续若对比两种方案，应实测建索总耗时、叶节点平均填充率及缓冲池刷盘页数。

### 2.6 删除索引时字段索引标记的全表重置与增量重算

在 `src/system/sm_manager.cpp` 的 `drop_index` 实现中，我在注释里记录了另一个在编码时直接发现的优化点：当前删除索引时先将 `next_tab.cols` 中**所有字段**的 `col.index` 全部重置为 `false`，再遍历 `next_tab.indexes` 中剩余的每条索引重新将其涉及列的 `index` 置为 `true`（`这可能会是一个后续的性能优化点, 不要全部重置再恢复`）。

虽然 `ColMeta::index` 是可由 `TabMeta::indexes` 推导的派生属性，这样做能保证逻辑简单且与反序列化推导结果一致，但当表的字段数和既有索引较多时，每次删索引都会对无关字段和其余索引做冗余遍历。改进方向是**增量局部重算**：仅针对本次被删除索引所包含的 `col_names` 集合，检查每个字段是否仍出现在剩余索引定义中，仅在确认不再被任何索引引用时才将其 `index` 标记设为 `false`。

## 3. 实验总结（不超过 100 字）

本实验实现了系统目录管理与 DDL、DML 算子及排序归并连接，理解了火山模型迭代契约、复合键编码与同键分组物化机制，完成测试环境配置与全部 6 项测试。个人体会详见 1.1。
