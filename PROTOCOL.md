# usb_responder 协议说明（v1）

本文档描述 `usb_responder` 当前实现的 USB 应用层协议，供 PC/Android 客户端对接使用。

## 1. 总体设计

- 传输层：FunctionFS，单接口，2 个 bulk 端点（IN/OUT）。
- 应用层：自定义二进制帧（小端序，length-prefix，CRC32）。
- 协议版本：`1`（帧头 `version` 字段）。
- 魔数：`0x45504153`（ASCII: `EPAS`）。

## 2. 帧结构

每一帧由固定 24 字节头 + payload 组成。

```text
offset  size  field
0       4     magic (u32, little-endian) = 0x45504153
4       2     version (u16) = 1
6       2     type (u16)
8       4     flags (u32)  // 当前实现预留，通常为 0
12      4     request_id (u32)
16      4     payload_len (u32)
20      4     payload_crc32 (u32, 对 payload 计算)
24      N     payload
```

校验规则：
- `magic/version` 不匹配 => 丢弃。
- `payload_len` 与实际长度不一致 => 丢弃。
- `payload_crc32` 不匹配 => 丢弃。
- `payload_len` 上限 **8 MiB**（双向）。设备端拒收超限帧；`pyhost` 与
  `devman_web` 的 `MAX_PAYLOAD` 同为 8 MiB，超限响应也会被主机丢弃。
  更大的数据：上传走 FILE_PUT 分片，下载走 FILE_GET 的 `offset`/`length`
  分段（见 §5.3），单帧上限不构成文件大小限制。

## 3. 消息类型

### 3.1 基础类型

- `1` `HELLO`
- `2` `STATUS`
- `3` `ERROR`

### 3.2 文件相关

- `10` `FILE_PUT_BEGIN`
- `11` `FILE_PUT_CHUNK`
- `12` `FILE_PUT_END`
- `13` `FILE_GET`
- `14` `FILE_LIST`
- `15` `FILE_DELETE`
- `16` `FILE_RENAME`
- `17` `FILE_MKDIR`
- `18` `FILE_STAT`

### 3.3 命令执行

- `20` `COMMAND_EXEC`
- `21` `COMMAND_RESULT`

### 3.4 设备信息

- `30` `DEVINFO`

### 3.5 Next 干员素材

启用 `EPASS_OPERATOR_CATALOG` 时，`31 OPERATOR_CATALOG` 的 payload 为 UTF-8 的 `/`；
`32 OPERATOR_THUMBNAIL` 的 payload 为 `/assets/<目录名>` 或 `/sd/assets/<目录名>`。
请求和成功回复均为原始 UTF-8 字节，无 NUL、换行或 KV 封装。成功回复沿用消息类型，
内容是可经 FILE_GET 读取的快照或 JPEG 绝对路径。失败返回标准 ERROR。

`33 OPERATOR_MANAGE` 直接传输一项 UTF-8 JSON 请求，成功回复同类型 JSON。板端
`epass-operators` 处理 begin、keep、prepare、commit、end、export、delete、rescan
和 poll。prepare 返回隔离的暂存目录与清单文件路径，可用 EPAS 文件操作分块写入。
commit 校验完整包与 SHA-256；end 或断线租约到期后，原子替换播放索引，发布已成功项。

## 4. KV payload 编码（用于大部分控制类消息）

很多消息 payload 使用 KV 编码：

```text
u16 count
repeat count times:
  u16 key_len
  u16 value_len
  bytes[key_len]   key (UTF-8, 无 '\0')
  bytes[value_len] value (UTF-8, 无 '\0')
```

常见键：
- `path`
- `from`
- `to`
- `parents`（可选：`1` / `true` / `yes` 表示创建父目录，见 `FILE_MKDIR`）
- `desire_storage`（可选：`nand` / `sd`，写入类 API 的期望存储校验）
- `perm`（可选：`FILE_PUT_BEGIN` 上传完成后设置的文件权限，4 位八进制，如 `0644`、`0755`）
- `status`
- `message`
- `files` / `dirs`（`FILE_LIST` 成功应答：按行分隔的条目名）
- `owner` / `perm` / `size` / `type`（`FILE_STAT` 应答，见下文）

## 5. 典型交互流程

## 5.1 握手

1) Host -> `HELLO`  
2) Device -> `STATUS`（`service=usb_responder`, `version=1`）。支持带偏移上传时另有 `file_put=offset-sha256`。支持设备端条件提交时还返回 `file_commit=conditional-v1`。帧头版本、消息编号和上传载荷均不变。

## 5.2 上传文件

### 带偏移上传

双方均支持 `offset-sha256` 时使用以下四种消息。每次发送使用独立的帧头 `request_id`，按同一编号等待 `STATUS` 或 `ERROR` 后再发送下一帧。

| 消息 | 载荷和应答 |
| --- | --- |
| 40 `PUT_BEGIN_V2` | KV 包含 `path`，可选 `desire_storage` 和 `perm`。以本帧编号作为传输编号，成功时从应答 KV 的 `token` 读取 16 位十六进制非零会话标识 |
| 41 `PUT_CHUNK_V2` | 传输编号 u32、会话标识 u64、文件偏移 u64、非空数据。数字按小端序发送 |
| 42 `PUT_END_V2` | 传输编号 u32、会话标识 u64、总长度 u64、完整文件 SHA-256 的 32 字节原始摘要。长度或摘要不符时丢弃暂存 |
| 43 `PUT_CANCEL_V2` | 传输编号 u32、会话标识 u64。取消未完成的上传 |

偏移从零开始，按实际数据长度累加。仅在上一块的偏移、长度和摘要均相同时重复确认，不追加数据。相邻两块可以内容相同。更早的分块、跳跃偏移、内容冲突或过期会话均返回错误。pyhost 在发送完整分块但没有收到任何确认字节时，最多重发该块一次，首次等待最多 60 秒。发送失败、收到半帧、校验失败或结束应答丢失均不自动重发。结束应答丢失时先核对成品。

### V2 条件提交

声明 `file_commit=conditional-v1` 的服务对全部 V2 上传启用条件提交，包括旧客户端发来的 V2 请求。无需新增请求参数。BEGIN 固定父目录及目标普通文件的描述符、状态和 inotify 监听，或记录目标不存在。符号链接和其他非普通目标会被拒绝。依赖 Linux 的 procfs、inotify 和文件系统的 `renameat2(RENAME_NOREPLACE)` 支持，失败时不降级覆盖。

END 核对会话、长度、SHA-256、暂存及父目录。新文件只发布到空闲名称。覆盖时先核对原文件，移至同目录随机的 `.epass-saved-*`，再核对实际移出的对象、元数据及写入事件，最后以禁止覆盖的方式发布。若发布失败，尝试按同一规则还原原文件。旧名在两次改名之间可能短暂不可见。此机制防止覆盖并发创建的文件，不保证断电恢复，也不能阻止其他进程继续通过旧描述符写入。

- `ERROR` 包含 `upload target changed` 时，本次上传已停止。刷新目录并核对目标后再决定是否重传。
- 无法还原，或发布后发现原文件变化、清理失败时，返回 `upload recovery required: .epass-saved-<16位十六进制数>`。此时新文件可能已经发布。请核对同目录的恢复文件与正式文件，不要自动重传或删除恢复文件。进程中断后也可能留下恢复文件。
- V2 成功回执仍为 `status=ok`。END 返回错误后不续用该会话。只有 `file_put` 而无条件提交标记时，客户端不能假设设备复核过原目标。

### 兼容顺序上传

旧设备或旧客户端使用 10、11、12。BEGIN 的 KV 与上面相同，CHUNK 的载荷为小端 u32 传输编号和数据，END 的载荷为该编号。设备会顺序追加每一块，无法区分重发与相邻的相同内容。中断后重新开始整份上传，切勿单独重发分块。

### 暂存与清理

- 最多同时上传 16 份文件。使用相同编号重新 BEGIN 会丢弃原会话。不同编号可以在不同目录上传同名文件。通过符号链接或绑定挂载访问同一目录时，服务按父目录的设备号、inode 和文件名检查占用，即使目标尚未创建也会拒绝冲突。
- 服务在目标目录独占创建 `.epass-usb-*`，保留已有的同名 `.part`。先检查写入、权限、同步和关闭结果，再改名发布。提交和清理前核对暂存文件与打开的文件描述符，路径已被替换时保留替换物。
- 另一上传占用目标或暂存时，BEGIN 返回 `upload target busy`。通过 `FILE_DELETE` 或 `FILE_RENAME` 删除、移动或覆盖这些文件及其上级目录也会收到该错误。`FILE_MKDIR` 不能用新目录占用尚未发布的目标，递归创建父目录时也逐级检查。可继续使用已有父目录、创建同级目录。此保护只覆盖本服务的文件接口，传输期间不要用外部命令改动这些路径。
- pyhost 在读取本地文件或执行进度回调时中断，会尝试发送 `PUT_CANCEL_V2`。若中断发生在分块收发途中，不追加取消帧。请重新建立连接，或等原会话过期后重传。
- 每个会话独立计时。300 秒未继续上传时，即使其他传输仍在进行或连接停在半帧，服务也会回收该会话。因 DISABLE、UNBIND、读取失败或挂断而关闭数据端点时，立即清理全部未完成的上传。

**存储空间预留**：为避免把设备写满到 0 字节（会连日志/元数据都写不进），上传时设备端
为目标文件系统保留 **5 MiB** 空闲。检查发生在 `FILE_PUT_BEGIN`（开局就不足即拒）和上传
途中（约每写 1 MiB 主动回写后核对一次可用空间）。可用空间跌破预留即返回
`ERROR: insufficient storage: keep 5MB free` 并销毁 session。由于是 ~1 MiB 粒度检查，
最坏情况会侵入预留约 1 MiB，故实际最低空闲落在 4 MiB 上下、永远到不了 0。客户端应把
这个 `ERROR` 当作"设备没地方了"，提示用户清理后重试，而非重试原上传。上传大文件前也可
先用 `DEVINFO` 读 `nand_free_bytes`/`sd_free_bytes` 预判（自行留同等余量），避免灌到
一半才被拒。

## 5.3 下载文件

**整文件单帧模式**（≤ 8 MiB）：

1) Host -> `FILE_GET`，KV: `path=<relative_path>`  
2) Device -> `FILE_GET`，payload 为文件原始字节  
   - 失败返回 `ERROR`
   - 文件大于 8 MiB（帧 payload 上限）返回 `ERROR`：
     `file too large: <N> bytes (limit 8388608), use ranged FILE_GET (offset/length)`

**分段模式**（任意大小，> 8 MiB 必须用它）：

1) Host 先 `FILE_STAT` 拿文件大小  
2) 循环 Host -> `FILE_GET`，KV: `path` + `offset=<u64 十进制>` +
   `length=<u32 十进制, ≤ 8 MiB>`  
3) Device -> `FILE_GET`，payload 为 `[offset, offset+length)` 与文件实际
   范围交集的字节：
   - `offset` 超出文件末尾 => 空 payload（EOF）
   - `length` 缺省 => 取剩余长度（同样受单帧 8 MiB 上限约束）
   - `length` 超过 8 MiB => `ERROR: invalid length`
4) Host 依次拼接分段；累计字节数达到 `FILE_STAT` 的大小即完成。若中途
   收到空 payload 或总长对不上，说明文件在传输期间被修改，整体作废重拉。

每个分段是独立的完整帧，`payload_crc32` 只对该分段计算。`pyhost` 与
`devman_web` 对 ≤ 8 MiB 的文件保持单帧模式（兼容不认识 `offset` 参数的
旧固件——旧固件会忽略未知 KV 返回整文件），大文件自动分段（默认 4 MiB）。

设备端行为（两种模式相同）：
- 响应是流式发出的（先整读一遍待发区间算 CRC，写出帧头后再分块边读边发），
  内存占用与文件大小无关；
- 帧头一旦发出即承诺 `payload_len` 字节。若文件在发送过程中被改小，
  设备端补零凑齐长度以保证字节流对齐——此时 `payload_crc32` 必然不匹配，
  主机按校验失败丢弃该帧即可，连接本身不受影响。

## 5.4 列目录

1) Host -> `FILE_LIST`，KV: `path=.`（或子目录）  
2) Device -> `STATUS`，**仅**两个键：  
   - `files`：非目录项（普通文件、符号链接、设备等）名称，每行一个，UTF-8  
   - `dirs`：子目录名称，每行一个，UTF-8  
   不含 `.` / `..`；某一类为空时对应值为空字符串。

## 5.4.1 路径状态（stat）

1) Host -> `FILE_STAT`，KV: `path=<relative_path>`  
2) Device -> `STATUS`，KV：  
   - `owner`：`用户名:组名`；若无 passwd/group 解析则退化为 `uid:gid`（十进制）  
   - `perm`：低位权限，4 位八进制（`st_mode & 07777`，如 `0644`、`0755`）  
   - `size`：十进制 `st_size`（目录为目录项所占块统计的内核语义，`lstat` 结果）  
   - `type`：`file` / `dir` / `link` / `other`

失败返回 `ERROR`。

## 5.5 删除 / 创建目录 / 重命名

- 删除路径：`FILE_DELETE`，KV: `path=<relative_path>`，可选 `desire_storage=nand|sd`  
  - 普通文件或符号链接：unlink。  
  - 目录：**递归删除**其下所有内容，再 `rmdir`（等价于受限根目录内的 `rm -rf`）。
- 创建目录：`FILE_MKDIR`，KV: `path=<relative_path>`，可选 `parents=1`（或 `true`/`yes`）、`desire_storage=nand|sd`  
  - 无 `parents`：只建最后一级（父目录须已存在）。  
  - 有 `parents`：沿路径逐级 `mkdir`（类似 `mkdir -p`）。
- 重命名：`FILE_RENAME`，KV: `from=<path1>`, `to=<path2>`，可选 `desire_storage=nand|sd`
  - 若 `from` 与 `to` 位于不同存储，返回 `ERROR`；客户端应改用复制后删除。

成功返回 `STATUS`，失败返回 `ERROR`。

## 5.6 设备信息

1) Host -> `DEVINFO`，无 payload
2) Device -> `DEVINFO`，KV：

   - `model` 来自 `/proc/device-tree/model`，显示 BMC NVS 中的机型名称
   - `platform` 来自 `/proc/device-tree/srgn,platform`，当前平台为 `srgncity`
   - `arch` 来自 `uname(2)` 的 `machine`，当前架构为 `riscv64`。主机根据平台与架构判断兼容性，型号只用于显示
   - `kernel`：来自 `uname(2)` 的 `release` 字段
   - `rootfs`：`/etc/os-release` 全文（多行，UTF-8）
   - `app`：`/run/epass-packages/live/drm_app/app_720 version` 的标准输出（trim）
   - `sd_mounted`：`1` 表示 `/sd` 当前挂载到 mmc 设备，`0` 表示未挂载或来源不是 mmc
   - `nand_total_bytes` / `nand_free_bytes`：`/` 所在文件系统容量和可用空间，十进制字节数
   - `sd_total_bytes` / `sd_free_bytes`：`/sd` 已挂载到 mmc 时的容量和可用空间；未挂载时为 `0`

任一字段获取失败返回空字符串；不会因为某项失败而整体失败。
`app` 字段执行有 3000ms 超时，超时或非零退出按空处理。

## 6. 命令执行帧

`COMMAND_EXEC` payload（二进制）：

```text
u32 timeout_ms
u32 max_stdout
u32 max_stderr
u32 command_len
bytes[command_len] command_utf8
```

设备执行方式：`/bin/sh -c <command>`（开发板场景默认开放）

`COMMAND_RESULT` payload（二进制）：

```text
u32 exit_code
u8  timed_out   // 0 或 1
u8  reserved[3]
u32 duration_ms
u32 stdout_len
u32 stderr_len
bytes[stdout_len] stdout
bytes[stderr_len] stderr
```

超时处理：
- 先向进程组发送 `SIGTERM`；
- 若仍未退出，升级 `SIGKILL`；
- `timed_out=1`，并返回已捕获的输出与退出码。

## 7. 路径与安全约束

- 仅允许相对路径，不允许以 `/` 开头。
- 禁止 `..` 路径穿越。
- 文件操作按设备根文件树解析：`foo/bar` 映射到 `/foo/bar`，`sd/foo` 映射到 `/sd/foo`。
- `sd` 或 `sd/...` 被视为 SD 存储路径；其他路径被视为 NAND 路径。
- SD 写入类操作要求 `/sd` 当前确认为 mmc 挂载，否则返回 `ERROR`，避免 SD 未挂载时误写入 NAND 上的 `/sd` 目录。
- 写入类 API 的 `desire_storage` 只做校验，不参与路径重写；期望存储和路径实际存储不一致时返回 `ERROR`。

## 8. 错误语义

- 业务错误统一返回 `ERROR`，KV: `message=<错误文本>`。
- 协议层错误（魔数、长度、CRC 不合法）通常直接丢帧或中断当前会话。

`message` 文本以底层 errno 为主、不保证稳定，客户端应展示给用户而非用于程序分支；
但下列上传类 message 语义固定，值得识别（详见 §5.2）：

| message | 触发点 | 客户端应对 |
| --- | --- | --- |
| `no free upload session` | `FILE_PUT_BEGIN`，16 个 session 槽用尽 | 等在途上传结束后重试 |
| `upload target busy` | 上传、创建目录、删除或改名与在途上传冲突 | 等原传输释放路径后重试，或改用其他目标 |
| `insufficient storage: keep 5MB free` | BEGIN 或途中，可用空间跌破 5 MiB 预留 | 当作磁盘满，清理后重传 |
| `upload session not found` | CHUNK/END 的 transfer_id 无对应 session | 通常是上一帧已失败销毁了 session，别再续发，重新 BEGIN |

上述任一 `ERROR` 出现在 CHUNK/END 时，设备端 session 已销毁（§5.2），不可对同一
transfer_id 继续发帧。

## 9. 端点与 FunctionFS 说明

- 程序参数 `--ffs` 指向 FunctionFS 挂载目录（例如 `/dev/ffs-epass`）。
- 程序会打开：
  - `ep0`：写 descriptors/strings，收事件
  - `ep1`：bulk IN（设备 -> 主机）
  - `ep2`：bulk OUT（主机 -> 设备）
- 在收到 `FUNCTIONFS_ENABLE` 后进入数据收发。
- 当前 descriptors 使用 vendor-specific 单接口、2 个 bulk 端点。全速端点包大小为 64，高速为 512。

### 9.1 USB request 分片与帧边界

协议帧边界不等于 USB bulk transfer 边界。一个协议帧可能被拆成多个 USB request，也可能多个小帧在内核/用户态缓冲中连续出现。因此两端实现必须按帧头 `payload_len` 重新组帧，不应假设一次 `read()` 就得到一个完整协议帧。

当前工程实现采用以下策略：

- `usb_responder` 设备端从 `ep2` 读取时，单次 `read()` 限制为 `16 KiB`，读到的数据进入内部 RX buffer，再按 24 字节头和 `payload_len` 切出完整帧。
- `usb_responder` 设备端向 `ep1` 写响应时，先单独写出 24 字节帧头，再按
  `16 KiB` 分片写出 payload（帧头会自成一个短包，主机按字节流缓冲不受影响）。
  **设备端 bulk IN 不补 ZLP**：主机按"还缺多少字节"读（下一条），传输边界由
  短包或收满请求量提供，不需要设备补收尾包。历史上这里按帧总长 `%64==0` 补过
  一次 ZLP，已移除——它既不可能有用，又会导致连接死锁，见 §9.4 第 7 条。
- 主机端读 IN 时**必须把 0 长度读（ZLP）当作正常的传输边界**：忽略它并继续读，而不是当成超时/断开错误。真正的超时由各自的 USB API 以异常/负返回值体现。
- 主机端读 IN 的请求长度**必须按"当前还缺的字节数"向上取整到端点包大小**，
  不能固定发大请求依赖短包收尾（见 §9.4 第 1 条，这是 web 端曾经的必卡 bug）。
- `pyhost` 主机端写 OUT 时按 `16 KiB` 分片；上传文件默认单个 `FILE_PUT_CHUNK` 的文件数据约为 `16 KiB - 4`（前 4 字节用于 `transfer_id`）。
- `pyhost` 主机端读 IN 时维护内部 RX buffer，按协议帧长度重组。

这些分片大小不是协议的一部分，只是当前实现为了兼容 F1C/full-speed/低内存 Linux gadget 的工程选择。其他客户端可以使用不同大小，但建议单个 USB request 不要过大，尤其不要一次向 FunctionFS `read()` 或 `write()` 申请数 MB 缓冲。

### 9.2 FunctionFS 低内存注意事项

在 F1C 等小内存设备上，FunctionFS 内核路径会按用户态 `read()`/`write()` 请求长度分配缓冲。如果设备端一次 `read(ep2, 8MB)`，可能触发内核 `__alloc_pages` warning 并返回 `ENOMEM`。因此设备端实现应使用较小固定块读取，再在用户态组帧。

常见现象与原因：

- `functionfs read size N > requested size 24`：用户态只请求 24 字节帧头，但主机实际发来了更大的 USB request。解决方式是设备端使用 RX buffer 按较大块读取并自行切帧。
- `ep_out read: Cannot allocate memory`：用户态单次 FunctionFS `read()` 请求过大，内核无法分配对应缓冲。
- `Cannot send after transport endpoint shutdown`：USB 断开、重新配置或 gadget disable 时端点被关闭，属于正常生命周期事件。当前实现会静默关闭端点并等待下一次 `FUNCTIONFS_ENABLE`。

### 9.3 半截帧失步与自愈

主机中途中止（页面刷新、传输报错、USB 瞬断）会在设备端留下收到一半的帧。
设备端协议状态只有在 USB reset / SET_CONFIGURATION / SET_INTERFACE 时才被
内核清零；主机若只是重新 claim 接口（Chrome 页面刷新即如此），残留的半截帧
会把后续所有请求的字节当作旧帧 payload 吞掉，表现为设备"永久无响应"。

两侧的对策：

- 设备端：等待同一帧的后续字节超过 **5 秒**（读间隔）或一帧累计 **10 秒**
  仍未凑齐（帧龄，覆盖 full-speed 下无短包收尾、陈旧字节与新请求在内核
  read 请求里合并成一次读的情形）即丢弃 RX buffer 重新对帧。失步后主机的
  第一个请求可能被旧帧吞掉，**重试一次（间隔 >5s）即恢复**。
- 主机端：连接时先做 USB reset（`devman_web` 的 `connect()` 已内置
  `device.reset()`），从根上保证每次会话从干净状态开始。`pyusb` 的
  `dispose_resources()` 释放接口时会发 `SET_INTERFACE`，效果等同。

### 9.4 客户端(主机端)实现踩坑清单

以下坑全部在真实客户端上踩过（多数出自 `devman_web`，用宿主端 fuzz
`devman_web/fuzz/run.mjs` 实证并回归；pyhost 因 pyusb 的读法天然免疫其中
几条）。新写客户端（Android/桌面等）请逐条对照。

1. **IN 读请求大小——最阴的一条**。设备端只在两种情况下产生 bulk IN 传输
   边界：某次 `write()` 长度不是包大小整数倍（末包为短包），或帧总长
   `%64==0` 时补的 ZLP。结合"帧头(24B)单独写、payload 按 16KiB 分片"的写法，
   当 **payload 长度 `%64==0` 且不等于主机单次请求长度的整数倍**时（例如下
   载 4096/8192 字节的文件、`COMMAND_RESULT` 恰好 64 字节即 stdout 44 字
   节——每 64 字节踩中一次），字节流会停在整包边界上：没有短包、也不满足
   ZLP 条件（帧总长 `%64==24`）。此时主机若固定请求 16 KiB 并等"收满或短包"，
   会**永远等不满**，表现为随机性下载/执行命令卡死直到超时。
   正确做法：按"当前还缺的字节数"向上取整到端点包大小发起读请求，收满即
   完成，不依赖短包（pyusb `read(max(size, mps))` 天然如此；WebUSB
   `transferIn`、Android `bulkTransfer` 都必须自己这么做）。
2. **主机写 OUT 同样要补 ZLP**。主机发出的帧总长是包大小整数倍时须追加一次
   零长度 `transferOut`，否则设备端 16 KiB 的 `read()` 等不到短包，请求帧
   挂在内核里、设备不应答（§9.1 的 ZLP 规则是双向义务）。
3. **坏帧不许抛错留缓冲，要 resync**。主机收到坏 magic/version、
   `payload_len` 越界、CRC 不符时，如果只是抛异常而不消费缓冲，那个坏头会
   永久留在 RX buffer 里，之后每个请求（包括重试和判活）都立刻死于同一个
   残头——一次比特错/一段垃圾就报废整条连接。必须像设备端
   `read_frame_buffered` 一样：视为失步，扫描下一个 MAGIC
   （小端字节序 `53 41 50 45`）重新对帧后继续收。
4. **半截帧要有 FRAME_STALE 等价物**。断帧的前缀往往带着**真 MAGIC**（就是
   响应帧被截断的头几个字节），后续新响应的字节会恰好补进 `payload_len` 字
   段的位置，拼出一个"magic/version 全对、长度巨大"的假帧头——第 3 条的
   resync 识别不了它，只会一轮轮空等超时。主机在读超时/传输失败时应把 RX
   buffer 里的残留字节整体丢弃（设备端靠 5s/10s 帧龄计时做同样的事）。
5. **超时恢复的三件事**。读写超时后：(a) 对设备做 USB reset 解除挂起的
   transfer 并清零设备端协议状态；(b) reset 成功后**同时清空宿主 RX
   buffer**——设备状态清了、宿主还留着半帧，下个请求照样把残头当帧解析；
   (c) reset 不可用的平台（WinUSB 常见）上，超时放弃等待的那个 IN transfer
   仍挂在内核队列里，设备下一批数据会**先落进它**——再发一个新请求只会两边
   互相偷字节。正确做法是把未决的 IN transfer 记下来复用（单飞），下次读继
   续等同一个，完成后字节照常进 RX buffer。
6. **所有响应都要核对 `request_id`**。超时/失败事务的应答可能迟到，混在下
   一个事务的响应前面。rid 不符的帧应当**静默丢弃继续收**（等价 pyhost 的
   drain），而不是当"响应类型错误"报出去；只对 rid 相符的帧检查类型。注意
   别只在部分请求类型上做（web 端曾只在 KV 类响应核对，`FILE_GET`/
   `COMMAND_RESULT`/`DEVINFO` 漏掉了）。
7. **别指望设备补 IN 方向的 ZLP，老固件补的那个还得排空**。ZLP 修复前的固件
   会在**应答**帧总长 `%64==0` 时追加一个零长度包。这个包**没有任何主机需要**
   （三个主机都按第 1 条读，收满就走），而设备那边 `write(fd,"",0)` 会一直
   **阻塞到主机把它取走**；阻塞期间设备不读 OUT 端点，主机的下一个请求被 UDC
   一路 NAK —— 双方互等，连接死锁。触发概率 1/64，表现是"请求发出去了没人应答"
   的随机卡死（`devman_web` 上是素材一多就必现：列 256 个目录要发约 2000 个
   请求，应答长度撞上 64 倍数几乎是必然）。
   这个 ZLP 在设计上就不可能有用：补它的条件 `(24+payload)%64==0` 等价于
   `payload%64==40`，也就是 payload 永远不是 64 的倍数，而 payload 又是按
   `16 KiB`（`%64==0`）分片写的，末片必然是短包 —— 它恰好只在流已经有传输边界
   时才触发。**设备端已移除**（§9.1）。
   主机端为兼容已出货的老固件，仍应在收完一帧后按同一判据（**固定 64，不能用
   协商出的 `wMaxPacketSize`**，设备拿不到速率、一律按公约数补）把它读掉：
   - `devman_web`：投机挂一笔 `transferIn` 但不等它完成（`pendingRead` 会被
     下一次读复用），对新老固件都零代价；
   - `pyhost` / `devmanager`：用短超时读一次，读空说明固件已修，之后本连接不再排空。
   排空读若读到的是真数据（迟到帧），必须存进 RX buffer，不能丢。
8. **事务必须串行化**。协议是半双工"一问一答"，UI 并发触发的操作要在客户端
   排队（mutex/队列），交错发帧会让请求与响应错位、永久失步。
9. **回归工具**：`devman_web/fuzz/` 有按 USB 包粒度仿真设备端的宿主协议栈
   fuzz（边界扫描 + 故障注入 + 随机），上述 1/3/4/5/6/7 都有对应用例——仿真
   设备连 bulk OUT 的 `read()` URB 语义和 IN 方向 ZLP 的阻塞语义都建模了；
   改两侧帧收发逻辑后建议跑一遍 `node fuzz/run.mjs`。
   `devmanager` 侧对应 `UsbTransportTest`。

## 10. Windows WinUSB 说明

当前实现在 FunctionFS descriptors 中携带 Microsoft OS 描述符：
- Extended Compat ID: `WINUSB`
- Extended Property: `DeviceInterfaceGUIDs`

注意：Windows 自动绑定 WinUSB 还依赖 gadget/configfs 侧启用 OS descriptor（`os_desc/use`、`b_vendor_code`、`qw_sign` 及配置链接）。该部分由系统接入侧完成。

## 11. Gadget 启动脚本（参考）

仓库内提供示例脚本，完成 configfs 挂载、gadget 创建、`os_desc`、FunctionFS 挂载并后台启动 `usb_responder`：

- `scripts/usb_responder_gadget.sh start`
- `scripts/usb_responder_gadget.sh stop`

可通过环境变量覆盖 `FFS_INSTANCE`、`FFS_MOUNT`、`USB_RESPONDER`、`ID_VENDOR`、`ID_PRODUCT` 等，详见脚本头部注释。

## 12. pyhost 上位机（当前工程实现）

仓库内 `pyhost/` 是基于 `pyusb` 的参考上位机，使用 `uv` 管理虚拟环境：

```bash
cd pyhost
uv sync
uv run python -m pyhost --vid 0x1d6b --pid 0x0203 hello
uv run python -m pyhost --vid 0x1d6b --pid 0x0203 ls .
uv run python -m pyhost --vid 0x1d6b --pid 0x0203 put ./local.bin remote.bin
uv run python -m pyhost --vid 0x1d6b --pid 0x0203 cp a.bin b.bin assets/
uv run python -m pyhost --vid 0x1d6b --pid 0x0203 get remote.bin ./out.bin
uv run python -m pyhost --vid 0x1d6b --pid 0x0203 exec -- uname -a
```

`cp` 支持批量上传和 `-r` 递归复制。目标为目录时复制到 `目标/源文件名`。默认用本地文件权限填充 `perm`，只复制权限位。每个文件按[上传协议](#52-上传文件)协商带偏移上传或兼容顺序上传，递归复制时另用 `FILE_MKDIR` 创建目录。

也可以使用 `pyproject.toml` 中注册的入口：

```bash
uv run epass-host --vid 0x1d6b --pid 0x0203 hello
```

`--vid/--pid` 由 gadget/configfs 侧决定，示例脚本默认是 `0x1d6b:0x0203`。如同时存在多个设备，可用 `--serial` 进一步筛选。

## 13. 工程化与排错建议

- 部署新版本后需要替换对侧实际运行的 `USB_RESPONDER` 路径（脚本默认 `/usr/bin/usb_responder`），并重启 gadget。
- 文件协议路径默认从设备 `/` 解析。上传返回 `begin upload failed: fopen ...` 时，优先检查目标目录是否存在、是否可写、文件系统是否只读；写入 `sd/...` 时还要检查 `/sd` 是否挂载到 mmc。
- 文件路径只允许相对路径；绝对路径和 `..` 会被拒绝。
- 主机端若看到 `ERROR`，应解析 KV 中的 `message` 并展示给用户。当前设备端会尽量返回底层 errno 文本，便于定位权限、目录不存在、空间不足等问题。
- 不建议在全速 USB 上使用过大的上传 chunk。当前 `pyhost` 默认约 16KiB，吞吐和稳定性在 F1C 这类设备上更均衡。
- 原有 `build/` 目录若 CMake cache 记录了旧路径，可以新建独立构建目录，例如：

```bash
cmake -S . -B build-cursor
cmake --build build-cursor
ctest --test-dir build-cursor --output-on-failure
```

## ePass Next 软件管理

APP USB 消息 34 的请求和回复均为 UTF-8 JSON。请求交给板端 `epass-packages manage`，包含 `action`。目录请求 `catalog` 返回 `path`，通过原有文件接口读取。使用 `prepare` 和 32 位小写十六进制作业 ID `job`、目标盘 `storage`（`nand` 或 `sd`）获取暂存路径 `stage`。手机请求包含 `scope`，系统更新使用 `system`，独立应用使用 `app`，板端根据 ROM 清单复核归属。上传单个 `.eppk` 后用同一 ID、范围和目标盘发 `plan`、`install` 或 `repair`。移除用 `remove` 加目录 ID `id`，同样先准备目标盘。用 `poll` 加作业 ID 等待 `pending=false`，检查 `error`。板端拒绝换卡前准备的请求。Wi-Fi EFS1 操作 17 使用相同 JSON。
