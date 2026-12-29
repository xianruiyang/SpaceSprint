# 扫描、实时更新与清理

[返回项目首页](../README.md) · [性能与准确性记录](benchmarks.md)

## 扫描路径和统计规则

| 场景 | 方案 | 关键判断 |
| --- | --- | --- |
| 普通权限、指定目录 | 以目录为单位，用 [GetFileInformationByHandleEx](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-getfileinformationbyhandleex) 批量取名称、ID、大小和属性，优先采用 [FILE_ID_EXTD_DIR_INFO](https://learn.microsoft.com/en-us/windows/win32/api/winbase/ns-winbase-file_id_extd_dir_info)。不支持时退回常规目录枚举。 | 不为每个普通文件单独打开句柄。只扫描用户选择的范围，拒绝访问的子树显示为未统计。 |
| 本地 NTFS 整卷（实验） | [卷记录读取](../src/volume_layout.cpp)用 [FSCTL_QUERY_FILE_LAYOUT](https://learn.microsoft.com/en-us/windows-hardware/drivers/ifs/fsctl-query-file-layout) 分页取得文件名和数据流信息。[卷目录组装](../src/volume.cpp)处理父目录晚于子项出现的情况。 | 仅命令行显式指定时尝试，不自动提权。失败时丢弃临时索引后走目录路径。图形版选盘也走普通目录枚举。[卷访问限制](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilew) |
| 局部重扫 | [rescan](../src/scan.cpp) 检查父路径并只枚举指定子树，复用其余部分的已知条目，在内存重新合并硬链接并计算祖先合计。 | 其他位置的同期改动需要另行刷新。后续考虑通过已有 [USN 变更日志](https://learn.microsoft.com/en-us/windows/win32/api/winioctl/ns-winioctl-read_usn_journal_data_v0) 识别改动范围，不开启或重置系统日志。 |

**为何不能只读 USN？** [USN_RECORD_V2](https://learn.microsoft.com/en-us/windows/win32/api/winioctl/ns-winioctl-usn_record_v2) 给出名称、父子 ID 和变化原因，没有逻辑大小和分配大小。只比较枚举名称的耗时会高估效果。整卷候选必须计入补查、组树、去重和绘制。Windows SDK 的 `um/winioctl.h` 定义了名称、流大小和无分配簇流的查询选项。原型需覆盖驻留小文件、空文件和稀疏文件，不能漏掉零分配记录。[查询选项](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/ns-ntifs-_query_file_layout_input)

**并发与内存。** [目录扫描器](../src/directory.cpp)为每个线程复用一个 64 KiB 读缓冲区，按批合并。目录保留父节点和短名称，文件名连续存储，按需拼路径。文件 ID 映射到唯一文件对象，排行仅维护前 N 项。命令行默认只在完成时取快照。图形版通过 [后台扫描会话](../src/ui/scan_session.cpp) 订阅进度。发现首批文件后按批次发布，后续间隔至少 100 毫秒，完成时立即交付最终结果。[视图生成器](../src/ui/view_model.cpp) 按当前路径构建树图和列表。扫描完成后，在小于总条目数八分之一的子树内筛选排行时，复用该子树的文件条目编号。较大范围仍顺序读取，避免复制一份接近全量的编号表。点按期间暂缓替换布局，避免双击落在两个不同目标上。

**统计口径。** 默认统计主数据流的分配大小，可切换逻辑长度。目录批量记录中已有两项大小，压缩、稀疏等特殊文件按需打开句柄，使用 [FILE_STANDARD_INFO](https://learn.microsoft.com/en-us/windows/win32/api/winbase/ns-winbase-file_standard_info) 核对。驻留文件也可能有非零分配大小。该数值不等于独占数据簇、整卷已用空间或删除后可释放字节。排除备用数据流、文件系统元数据、重解析点及其目标。扫描期间的外部写入可能产生时点差异。

**硬链接。** 同卷按文件 ID 合并[硬链接](https://learn.microsoft.com/en-us/windows/win32/fileio/hard-links-and-junctions)。`usage.paths`、`path_logical`、`path_allocated` 按路径计数。`files`、`logical`、`allocated` 按唯一文件计数。多条路径的共同占用只归到它们在本次范围内的最近公共目录，采集到的路径仍分别列出。JSON 中的 `shared_here_*` 表示直接归于该目录的共享量，`charged_to` 给出归属。范围外仍可能有链接，删除预览还需要复核当前链接数。

## 批量清理与资源管理器同步

清理只在图形版提供。选择项目后先生成[预览](preview.png)，同一目录和它的子项同时勾选时只处理一次。清单按顶层项目分页，支持复制。会显示文件路径数、目录数、选中分配大小、已知共享量或预计释放上限。确认前可以取消，确认后点击「停止任务」或按 Esc 可请求停止。已提交的操作可能继续完成，已完成的部分不会回滚。

| 模式 | 执行方式 | 范围与限制 |
| --- | --- | --- |
| 移入回收站 | 本地固定 NTFS 卷上，文件和目录合计至少 1,024 项的目录优先交给 Windows [ITransferSource::RecycleItem](https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-itransfersource-recycleitem)，最多 8 个独立目录并行。普通项目和无法建立直接回收接口的项目使用 [IFileOperation](https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nn-shobjidl_core-ifileoperation)，每批最多 128 项。两条路径都核验身份、系统回执和原路径。 | 回收的是**操作当时的整个目录**，包括隐藏项和预览后新增的内容。已提交的操作不会自动重试，也不会转为永久删除。直接回收时应用不主动登记资源管理器的 Ctrl+Z 撤销记录，恢复时请在系统回收站选「还原」。 |
| 永久删除 | 使用确认时的扫描清单。本地固定 NTFS 卷上，至少 4,096 条文件路径时，按逻辑处理器数量分配最多 16 个工作线程。其余批次最多 4 个。按父目录分配文件，超大目录再分块。核验父目录链，在同一[文件句柄上提交删除](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-setfileinformationbyhandle)，最后从底向上移除空目录。 | **无法撤销。** 只处理清单中的路径，跳过身份、类型或文件长度已变化的项目。新出现的子项会让目录保留下来。按身份和长度核对不会识别同一文件等长改写。永久删除不做物理擦除。 |

- **范围核对**　不允许将扫描根本身作为目标。执行前核对卷、父目录、路径和文件身份，跳过未完整读取、身份不明或包含[重解析点](https://learn.microsoft.com/en-us/windows/win32/fileio/reparse-points-and-file-operations)的目录。系统回收操作按路径执行，最后一次检查与实际操作之间仍有并发变化窗口。程序不自动提权、修改权限、结束占用进程或清空回收站。
- **结果与重试**　点击「查看结果」或「清理记录」可查看本次窗口最近一份结果。按顶层项目区分成功、失败和未完成。部分删除会保留首个失败位置及已处理数量。可「重新预览未完成项」，需再次确认。
- **占用变化**　清理后重新统计受影响的目录，分别显示扫描范围的分配大小变化及操作前后[卷可用字节差](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getdiskfreespaceexw)。[回收站仍可能占用空间](https://learn.microsoft.com/en-us/dotnet/api/microsoft.visualbasic.fileio.recycleoption)，硬链接、其他程序的写入和[未关闭的句柄](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntddk/ns-ntddk-_file_disposition_information_ex)都会影响实测差值。
- **外部变化**　窗口用 [ReadDirectoryChangesW](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-readdirectorychangesw) 监听所选根目录内的变化。连续通知按父目录去重。空闲约 85 毫秒后，在下一次定时检查时开始更新。持续写入时约每 800 毫秒尝试发起一轮，上一轮仍在运行时保留后续变化。通知丢失、目录超过 16,384 个或累计路径超过 4,194,304 个 UTF-16 码元时，重新扫描所选范围。监听失败可点「重新连接」。根目录本身被移动时请重新选择路径。停止扫描后可按 F5 取得完整结果。
- **刷新开销**　[刷新引擎](../src/refresh.cpp)默认最多并行读取 4 个变化目录，遇到新子树会继续读取其内容。图形版在读取目录的同时比对旧记录，核对父目录、文件名、文件身份、逻辑大小和分配大小。单目录顺序一致时按位置比对，顺序变化时为尚未匹配的项建立临时查找表。确认无变化时保留快照和当前视图。
- **硬链接与内存复用**　扫描过程中使用按需分配的索引页串联同一文件的多个名称。后台根据保留和新发现的路径重新计算主名称、最近公共目录和共享量，再[原地整理记录](../src/scan.cpp)。同一身份的大小信息不一致时仍会复核。清理预览持有旧快照或大量删除后需要释放多余容量时，会单独构建结果。缓冲区扩容、整批替换或重新扫描子树也可能提高峰值。
- **整目录替换**　新子树直接读入待发布结果。手动局部重扫移交已读记录和文件身份索引。单目录原位替换时，按顺序核对同名文件，用位图跟踪大小或身份不同的项，合并完成前保留原结果。目录缩小时按已经读到的条目调整预留量。
  旧目录的文件记录连续且名称顺序已经核实时，新增和缺失的名称可以按序比较。输入退回到跳过的名称时，会把未匹配记录放回查找表，避免把乱序误认为删除。
- **当前目录和「其他项目」**　两种列表都能连续滚动。超过 512 项时，[视图生成器](../src/ui/view_model.cpp)集中存储名称和显示属性，按需拼接完整路径。排序方式一致且新旧列表至少四分之三的行可复用时，只排序变更行并合并到已有顺序。变化较大时重建显示属性，逐项确认名称集合相同才复用名称文本。已按名称有序的一至两段记录可合并后按大小稳定排序，其余输入使用比较排序。
  灰块明细沿用被点击层级的大小排序和截断位置，先确定成员，再筛选。左侧直接使用右侧可见行绘图，滚动无需重新扫描或排序。某个成员按面积绘制过小时，整屏改用带大小条的明细块。灰块只覆盖部分直属项，刷新选择时仍在原目录中核对移出灰块的项目。
- **全选和取消勾选**　[选择逻辑](../src/ui/selection.cpp)共享当时的大列表，单独记录取消勾选和跨目录追加的项目。刷新线程核对原路径、类型、卷和文件身份，界面接收整份核对结果。刷新期间改变选择会让旧选择的核对结果失效。批量复制和预览共用按名称排序的逻辑，排序可中断。大型列表跳过文件名的公共前缀，先比较接下来的四个 UTF-16 单元，相同再比较完整名称。
- **复制路径与清单**　[复制线程](../src/ui/clipboard.cpp)先计算文本长度，再按顺序直接写入最终的可移动内存块。交给窗口前不打开系统剪贴板。窗口在取得剪贴板访问权后再次核对序列号和所有者，检测到变化就放弃旧内容。复制状态、进度和翻页只更新相应区域，遇到同时发生的其他窗口变化仍完整重绘。
- **清理预览**　[预览程序](../src/cleanup.cpp)接收按路径排序的选择，逐项合并重复路径和父子目录。每个父目录前缀只存一份。大批量勾选共享原列表的只读文件名，零散选择保留各自的短名称。借助快照索引和按父目录、文件名建立的查找表匹配完整路径。同一父目录每批最多 256 项共享已核验的上级目录句柄，逐项核对类型、卷、身份和文件长度。存在硬链接时仍核算共享量。按 Esc 可取消预览。执行回收或永久删除时会重新核验，不复用预览时的句柄。

## 相关工具与设计参考

| 参考 | 已有能力 | 本项目的取舍 |
| --- | --- | --- |
| [SpaceSniffer 功能](https://www.uderzo.it/main_products/space_sniffer/features.html)与[使用技巧](https://www.uderzo.it/main_products/space_sniffer/tips_and_tricks.html) | 能边扫描边浏览矩形树图，支持过滤和变更更新。官方提到图形刷新频率和备用数据流扫描会影响速度。 | 首批结果先上屏。后台分批汇总，前台只更新当前视图，指针点击时稳定布局。 |
| [WizTree 扫描方式](https://diskanalyzer.com/about)与[局部重扫](https://diskanalyzer.com/download) | 官方说明 NTFS 整卷扫描直接读取主文件表（MFT），也支持选定目录重扫。 | 整卷和子目录分开选算法。先比较系统提供的批量接口，保留 MFT 作为后续候选。 |
| [TreeSize 清理操作](https://manuals.jam-software.com/treesize/EN/process_search_results.html) | 可以处理搜索结果，区分回收站和永久删除。 | 图与列表共用选择集，跨目录批量处理。每批给出成功、失败、未执行和空间变化。 |

## 研发顺序

| 阶段 | 可交付成果 | 决策依据 |
| --- | --- | --- |
| P0 · 只读引擎 | 已交付批量目录扫描、逐文件核对、目录汇总、大文件排行、JSON 导出和实验性整卷路径。 | 默认使用目录批量扫描。整卷候选还需真实权限与独立卷验证，详情见[性能与准确性记录](benchmarks.md)。 |
| P1 · 可视化 | 已交付边扫边看、矩形树图、目录下钻、大文件排行、筛选、跨目录选择和局部重扫。 | 可在扫描中浏览已统计内容。已停止、未完整读取和扫描完成分别标记，整卷性能待独立验收。 |
| P2 · 批量清理与同步 | 已交付批量回收、独立永久删除、预览、取消、未完成项重试、空间核对和外部变化监听。 | 已与资源管理器、旧版做相同目录样本的三轮对照，核对系统还原、保留项和占用变化。早期功能测试还覆盖硬链接与路径变化。 |
| P3 · 重复使用优化 | 已接入读取时比对、硬链接缓冲区复用、整目录替换、紧凑列表及增量排序、全选共享、后台复制、清理清单压缩、重复通知过滤和「其他项目」明细。 | 已用内存数据核对硬链接、单目录密集文件、批量增删移动、整目录替换、筛选、勾选、复制与清理预览。通知丢失时重新扫描所选范围。 |

**后续方向**　预览仍须保留用于复核的快照和目标清单。复制大量完整路径也需要按文本长度分配内存。变更日志、持久索引和按设备调度留待评估。整卷实验路径继续保持显式选择。
