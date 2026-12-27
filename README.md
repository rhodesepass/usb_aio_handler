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

以 [蓝牙适配器清单](apps/usb_ble/appconfig.json) 为例，应用类型使用 `bg`，前台应用使用 `fg`。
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

将 [usb_plugin.c](src/usb_plugin.c) 和 [usb_plugin.h](src/usb_plugin.h) 加入应用，
编译时包含 [ctl_sock.h](src/ctl_sock.h) 的目录并定义 `_GNU_SOURCE`。下例中的
`start_gadget`、`step_gadget`、`stop_gadget` 由应用实现。每次处理一次有超时的 USB 事件，
或将 `plugin.ctl_fd` 一起加入 `poll` 等待。完整例子见 [ble_main.c](src/funcs/ble/ble_main.c)。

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

运行插件进程回归。测试在临时目录使用真实的控制套接字和独占锁，模拟端点启停，
覆盖重复启动、停止请求、进程异常退出、服务断开和恢复。

```sh
(
    test_bin=$(mktemp) || exit
    trap 'unlink "$test_bin"' EXIT
    cc -D_GNU_SOURCE -std=c11 -Wall -Wextra -Werror -Isrc \
        tests/test_usb_plugin.c src/aio_log.c -o "$test_bin" && "$test_bin"
)
```

## 蓝牙适配器

先更新支持 SPI op 10 的 C3 固件，再安装提供 `/dev/epass-bmc-hci` 的 D1s 内核、
配套主界面和本服务，最后安装 `usb_ble` 应用。CMake 的 `usb_ble` 目标单独构建后台程序，
默认安装只包含服务和控制工具。制包时将构建目录的 `usb_ble` 可执行文件与
`apps/usb_ble/appconfig.json` 放在同一个 `usb_ble/` 目录。用数据线连接 Linux 电脑，
关闭通行证的飞行模式，断开手机蓝牙和
蓝牙键鼠，等固件升级完成。在通行证上选择「设置 → 连接与设备 → USB 模式 → 蓝牙适配器」。
仅在主机已连接且设备节点可用时显示该项。此选择只对本次连接生效。
接管期间手机蓝牙管理、擦身通信和本地 BLE 输入暂停，USB 管理连接也会断开。
退出时选择其他 USB 模式或拔线。下次连接仍按原首选项启动。

在电脑上用 `lsusb -t` 检查 `btusb`，再用 `bluetoothctl` 的 `list` 和
`select <地址>` 选中新出现的控制器，依次执行 `power on`、`scan le` 和 `scan off`。
还需用已知外设检查 GATT 读写、断开与重连。用通行证本地终端调试时，可执行
`usbaioctl menu`、`usbaioctl status` 和 `usbaioctl resume`。
`func=ble` 和 `plugin=1` 表示插件持有 USB，主机配置和控制器初始化可能仍在进行中。

- 设备与接口类均为 `e0/01/01`，开发用 USB ID 为 `1d6b:0207`。按
  [Bluetooth USB HCI 传输规范](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-61/out/en/host-controller-interface/usb-transport-layer.html)
  将命令、事件、ACL 映射到 EP0、中断 IN 和双向 Bulk 端点。只提供 BLE 数据接口，无 SCO 或经典蓝牙。
- 收到 FunctionFS `ENABLE` 后独占打开设备节点，D1s 仅转换 USB 和 H4 帧。
  插件默认使用标准 BLE。兼容性试验可从通行证本地终端进入已安装的应用目录，
  执行 `EPASS_HCI_COMPAT=1 ./usb_ble --usb`。插件在首次收发前请求 C3 开启兼容应答。
  开关仅对本次进程生效。Windows 兼容性仍待实测。
- 主机 10 秒内未配置、控制器拒绝接管、报文异常或传输持续受阻时退出。
  释放时先解绑 UDC，再回收线程、关闭控制器。启动失败会在重新枚举后的 USB 菜单中提示。
  `DISABLE` 和 `UNBIND` 立即结束会话。单纯挂起或停帧时按 FIDO 的外电策略确认拔线，
  保留期间持续读取 HCI 节点以续租。

在 Linux 主机运行以下回归。测试用本地套接字模拟端点和 HCI 设备，覆盖全速和高速描述符、
命令、事件、ACL 分片、反压、兼容开关、异常和重入。测试主动注入错误，最后一行应显示 `PASS`。

```sh
(
    test_bin=$(mktemp) || exit
    trap 'unlink "$test_bin"' EXIT
    cc -D_GNU_SOURCE -std=c11 -Wall -Wextra -Werror -Isrc -pthread \
        tests/test_ble.c src/aio_log.c src/aio_util.c -o "$test_bin" && "$test_bin"
)
```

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
