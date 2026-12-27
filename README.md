# usb_aio_handler

USB FunctionFS 管理器。greeter 收到主机的 `ENABLE` 事件后，启用上次选择的模式，
同时询问是否切换。首次连接时直接显示模式选择。除蓝牙适配器外，选择保存在 `/root/.epass/epass_usb_mode`。
`usbaioctl menu` 可直接打开选单，拔线时选择会在下次连接时生效。
FunctionFS 判断主机枚举。支持 `/sys/class/udc/<udc>/frame_number` 的内核也检测 USB 帧是否停滞，
用于处理拔线时未及时上报 FunctionFS 事件的控制器。

FIDO 模式下，主机挂起 HID 时也可能停止发送 USB 帧。收到 `SUSPEND`、`DISABLE`
或发现帧号停滞后，管理器先等待总线恢复（默认 2 秒）。超时后，只有
`/sys/class/power_supply/epass-bmc/status` 连续 4.5 秒为 `Discharging` 才回到 greeter。
外电仍在、读数未知或读取失败时保留 FIDO 并继续检查。收到 `ENABLE` 或 `RESUME`
会清除待确认状态。此接口来自 BMC 和内核轮询，快速拔插可能不会重新弹出选单。

## 蓝牙适配器

先更新支持 SPI op 10 的 C3 固件，再安装提供 `/dev/epass-bmc-hci` 的 D1s 内核、
配套主界面和本服务。用数据线连接 Linux 电脑，关闭通行证的飞行模式，断开手机蓝牙和
蓝牙键鼠，等固件升级完成。在通行证上选择「设置 → 连接与设备 → USB 模式 → 蓝牙适配器」。
仅在主机已连接且设备节点可用时显示该项。此选择只对本次连接生效。
接管期间手机蓝牙管理、擦身通信和本地 BLE 输入暂停，USB 管理连接也会断开。
退出时选择其他 USB 模式或拔线。下次连接仍按原首选项启动。

在电脑上用 `lsusb -t` 检查 `btusb`，再用 `bluetoothctl` 的 `list` 和
`select <地址>` 选中新出现的控制器，依次执行 `power on`、`scan le` 和 `scan off`。
还需用已知外设检查 GATT 读写、断开与重连。用通行证本地终端调试时，可执行
`usbaioctl select ble`、`usbaioctl status` 和 `usbaioctl resume`。
`func=ble` 表示当前 USB 功能，主机配置和控制器初始化可能仍在进行中。

- 设备与接口类均为 `e0/01/01`，开发用 USB ID 为 `1d6b:0207`。按
  [Bluetooth USB HCI 传输规范](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-61/out/en/host-controller-interface/usb-transport-layer.html)
  将命令、事件、ACL 映射到 EP0、中断 IN 和双向 Bulk 端点。只提供 BLE 数据接口，无 SCO 或经典蓝牙。
- 收到 FunctionFS `ENABLE` 后独占打开设备节点，D1s 仅转换 USB 和 H4 帧。
  服务默认使用标准 BLE。兼容性试验可在启动 `usb_aio_handler` 时设置
  `EPASS_HCI_COMPAT=1`，服务在首次收发前请求 C3 开启兼容应答。开关在服务进程内生效，
  重启时去掉该环境变量即可恢复默认行为。Windows 兼容性仍待实测。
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

运行主机端状态机回归测试：

```sh
(
    test_bin=$(mktemp) || exit
    trap 'unlink "$test_bin"' EXIT
    cc -D_GNU_SOURCE -std=c11 -Wall -Wextra -Werror -Isrc \
        tests/test_manager.c src/aio_log.c src/ctl_sock.c -o "$test_bin" && "$test_bin"
)
```
