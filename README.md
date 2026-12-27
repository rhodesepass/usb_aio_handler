# usb_aio_handler

USB FunctionFS 管理器。greeter 收到主机的 `ENABLE` 事件后，启用上次选择的模式，
同时询问是否切换。首次连接时直接显示模式选择。只有内置模式保存在 `/root/.epass/epass_usb_mode`。
`usbaioctl menu` 可直接打开选单，拔线时选择会在下次连接时生效。
FunctionFS 判断主机枚举。支持 `/sys/class/udc/<udc>/frame_number` 的内核也检测 USB 帧是否停滞，
用于处理拔线时未及时上报 FunctionFS 事件的控制器。

FIDO 模式下，主机挂起 HID 时也可能停止发送 USB 帧。收到 `SUSPEND`、`DISABLE`
或发现帧号停滞后，管理器先等待总线恢复（默认 2 秒）。超时后，只有
`/sys/class/power_supply/epass-bmc/status` 连续 4.5 秒为 `Discharging` 才回到 greeter。
外电仍在、读数未知或读取失败时保留 FIDO 并继续检查。收到 `ENABLE` 或 `RESUME`
会清除待确认状态。此接口来自 BMC 和内核轮询，快速拔插可能不会重新弹出选单。

## USB 插件

服务内置「文件 / MTP」「管理 APP」「FIDO 密钥」「仅充电」。其他模式由主界面读取已安装应用的
`appconfig.json`，按顶层 `usb_mode` 字段加入「设置 → 连接与设备 → USB 模式」。
服务通过 UIX 的 `UIX_USB_SELECT_PLUGINS`（位 19）声明插件支持。连接电脑后，主界面按应用类型
以前台或后台方式执行清单指定的入口，固定传入 `--usb`。插件不修改常规模式首选项。

以[蓝牙适配器清单](https://github.com/rhodesepass/epass-applications/blob/eprv/applications/usb_ble/appconfig.json)为例，应用类型使用 `bg`，前台应用使用 `fg`。
每个应用使用不同的 UUID 和模式 ID。模式 ID 符合 `[a-z][a-z0-9_-]{0,30}`，保留
`greeter`、`epass`、`mtp`、`fido`、`charge`、`none`。当前协议要求
`exclusive=true`、`requires_host=true`、`remember=false`。
`hide_from_apps` 可从普通应用列表中隐藏插件，`requires_bmc_hci` 可按 HCI 节点可用性过滤菜单。

### 交接与恢复

1. 插件进程先对 `/run/epass-usb-plugin.lock` 取得 `flock(LOCK_EX | LOCK_NB)`，
   保持文件描述符到清理完成。使用 `O_CLOEXEC`，不删除或替换锁文件。
2. 通过 `/tmp/usb_aio_ctl.sock` 的 Unix `SOCK_SEQPACKET` 连接发送一包 `acquire <id>`。
   收到 `OK` 后才可创建 gadget，收到 `ERR` 或连接失败则释放锁。内置服务此时已经解绑并拆除自己的 gadget。
   `usbaioctl status` 返回 `state=PLUGIN func=<id>` 和 `plugin=1`。
3. 后台插件保持同一控制连接，收到 `stop` 或连接断开时退出。插件启动失败时在原连接回送
   `failed`。服务在下次菜单中设置位 20，蓝牙适配器沿用专用的位 18。前台应用也可以在持锁后调用
   `/usr/sbin/usbaioctl acquire display` 一类的单次命令，随后由前台应用负责退出。
4. 插件退出时解绑 UDC、停止线程、关闭端点、卸载 FunctionFS、拆除 gadget，最后关闭控制连接和锁。
   服务取得锁后检查残留并恢复常规模式。通用 FunctionFS 插件可复用 `g1`、`ffs.plugin`、
   `/dev/ffs-plugin`，使服务能在插件崩溃后清理。独立的副屏使用 `epass-display`。
   自定义 gadget 布局需要配套清理逻辑。旧版副屏仍可使用 `display` 命令和原副屏锁。

在后台插件运行时可执行 `usbaioctl menu`。选择内置模式后，服务先请求插件退出，锁释放并成功切换后
才保存首选项。主界面切换两个插件时，在原 UIX 会话中发送 `release`，收到 `OK` 后轮询
`status`，等到 `plugin=0` 再启动下一个插件。服务在 `HANDOFF` 状态保留 5 秒，
逾时回到 greeter。没有菜单会话时，`release` 和 `resume` 均请求后台插件退出并恢复常规模式。
若插件已关闭控制连接，只能由其自行退出。服务不会在插件仍持锁时重绑 UDC。

### 后台插件入口示例

通用客户端由 [epass-applications](https://github.com/rhodesepass/epass-applications) 的 `eprv` 分支维护。
在应用合集中链接 [epass_usb_plugin](https://github.com/rhodesepass/epass-applications/blob/eprv/applications/common/usb_plugin/CMakeLists.txt) 并引用
[usb_plugin.h](https://github.com/rhodesepass/epass-applications/blob/eprv/applications/common/usb_plugin/usb_plugin.h)。
使用配套的 D1s SDK 时，改用 `#include <epass/usb_plugin.h>` 和 `-lepass_usb_plugin`。
应用通过控制套接字与服务交接，无需链接服务端代码。下例中的
`start_gadget`、`step_gadget`、`stop_gadget` 由应用实现。每次处理一次有超时的 USB 事件，
或将 `plugin.ctl_fd` 一起加入 `poll` 等待。完整例子见 [ble_main.c](https://github.com/rhodesepass/epass-applications/blob/eprv/applications/usb_ble/src/ble_main.c)。

```c
#include "usb_plugin.h"
#include <string.h>

int main(int argc, char **argv) {
    if (argc != 2 || strcmp(argv[1], "--usb")) return 2;
    usb_plugin_t plugin;
    if (usb_plugin_acquire(&plugin, "sample")) return 1;
    bool failed = start_gadget() != 0;
    while (!failed && !usb_plugin_stop_requested(&plugin)) {
        if (step_gadget(100) != 0) break;
    }
    stop_gadget();
    usb_plugin_release(&plugin, failed);
    return failed ? 1 : 0;
}
```

## 蓝牙适配器

本仓库构建 `usb_aio_handler` 和 `usbaioctl`。D1s 的 `usb_ble` 目标、应用清单和主机回归测试
均在[蓝牙适配器应用](https://github.com/rhodesepass/epass-applications/blob/eprv/applications/usb_ble/README.md)中。
部署时先更新支持 SPI op 10 的 C3 固件，再安装提供 `/dev/epass-bmc-hci` 的 D1s 内核、
配套主界面和本服务，最后[安装插件](https://github.com/rhodesepass/next-doc/blob/feature/usb-plugins/usb-plugins.md#安装和移除)。

通行证上选择「设置 → 连接与设备 → USB 模式 → 蓝牙适配器」后，可在本地终端执行
`usbaioctl status`。`func=ble` 和 `plugin=1` 表示插件持有 USB，主机配置和控制器初始化可能仍在进行中。
服务保留模式 `ble` 的启动失败提示位和 `ffs.ble`、`/dev/ffs-ble` 残留清理。
用 `usbaioctl menu` 切换模式，或执行 `usbaioctl resume` 请求退出插件。
服务交接与恢复见[管理器状态机](#管理器状态机)，实机检查见[蓝牙适配器联调](https://github.com/rhodesepass/next-doc/blob/feature/usb-plugins/testing.md#蓝牙适配器联调)。

## 管理 APP 模式

### 命令执行期间切换模式

切换 USB 模式会断开原管理连接。若在 `epntool usb exec` 执行期间切换，
设备上的命令仍按原超时规则运行，电脑可能收不到执行结果。重新连接后先检查执行状态，
避免重复执行会修改数据的命令。正常连接时仍按原协议同步收发。

以下 Linux 主机测试用本地套接字模拟 FunctionFS 端点。每轮先验证正常命令回包，
再分别验证端点禁用后的回包、执行命令时停止模块、端点禁用后的读取，共三轮。

```sh
(
    test_bin=$(mktemp) || exit
    trap 'unlink "$test_bin"' EXIT
    sh tests/build-epass-stop.sh "$test_bin" && "$test_bin"
)
```

### 文件上传

每个上传会话独占暂存文件。另一任务尝试写同一目标、在目标位置创建目录、移动或删除在用的文件和目录时会收到
`upload target busy`。等原任务结束再试。带偏移上传可以重试未收到确认的分块，旧协议中断后需重新上传整个文件。详见[上传协议](PROTOCOL.md#52-上传文件)。

更新并重启服务后，用 `epntool usb hello` 确认同时返回 `file_put=offset-sha256` 和 `file_commit=conditional-v1`。此时所有 V2 上传自动绑定原目标，无需修改客户端帧格式。普通文件被改写、替换、删除或原本空闲的文件名被占用时，请刷新目录后重新确认。出现 `upload recovery required` 时保留并核对同目录的 `.epass-saved-*` 和正式文件，避免立即覆盖。

在装有 PyUSB 的 Linux 主机上，从本仓库根目录运行以下回归。测试用管道连接 Python 客户端和 C 服务端，使用独立的临时目录。为缩短测试时间，下面将空闲超时改为 1 秒。验证默认 300 秒时去掉 `CFLAGS` 并把 `UPLOAD_IDLE_SECONDS` 设为 `300`。

```sh
(
    test_bin=$(mktemp) || exit
    trap 'unlink "$test_bin"' EXIT
    CFLAGS=-DUSB_RESPONDER_UPLOAD_IDLE_MS=1000 sh tests/build-upload.sh "$test_bin" &&
        USB_TEST_SERVER="$test_bin" UPLOAD_IDLE_SECONDS=1 python3 tests/test_upload.py -v
)
```

## MTP 会话通知

每次打开 MTP 会话时单独启动目录监听。关闭会话、USB 端点禁用或退出服务时，先回收监听线程和目录索引，再清除中断端点中尚未被电脑读取的通知，下一会话不会收到旧会话的目录变动；重新打开相同会话号时同样清空。

运行主机端会话回归测试。测试使用真实 inotify、会话操作和关闭流程，端点由管道模拟：

```sh
(
    test_bin=$(mktemp) || exit
    trap 'unlink "$test_bin"' EXIT
    sh tests/build-mtp-watch.sh "$test_bin" && "$test_bin"
)
```

交叉测试时通过 `CC` 和 `CFLAGS` 指定工具链，并用目标机 QEMU 运行产物。

## 管理器状态机

主界面暂时无法接收连接或请求时，USB 服务立即结束本次尝试，菜单启动请求按原有间隔重试。
已发出的请求最多等待 2 秒应答。FIDO 确认通信失败时仍拒绝本次请求。

以下测试运行真实管理循环，使用临时目录中的 Unix 套接字模拟主界面，验证监听队列满时
`status` 仍能应答、恢复后可以重开菜单，以及发送缓冲区满、对端关闭和应答超时的处理。

```sh
(
    test_bin=$(mktemp) || exit
    trap 'unlink "$test_bin"' EXIT
    cc -D_GNU_SOURCE -std=c11 -Wall -Wextra -Werror -Isrc \
        tests/test_ui_ipc.c src/aio_log.c -o "$test_bin" && "$test_bin"
)
```

运行主机端状态机回归测试：

```sh
(
    test_bin=$(mktemp) || exit
    trap 'unlink "$test_bin"' EXIT
    cc -D_GNU_SOURCE -std=c11 -Wall -Wextra -Werror -Isrc \
        tests/test_manager.c src/aio_log.c src/ctl_sock.c -o "$test_bin" && "$test_bin"
)
```
