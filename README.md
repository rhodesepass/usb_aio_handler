# usb_aio_handler

USB FunctionFS 管理器。greeter 收到主机的 `ENABLE` 事件后，启用上次选择的模式，
同时询问是否切换。首次连接时直接显示模式选择。选择保存在 `/root/.epass/epass_usb_mode`。
`usbaioctl menu` 可直接打开选单，拔线时选择会在下次连接时生效。
FunctionFS 判断主机枚举。支持 `/sys/class/udc/<udc>/frame_number` 的内核也检测 USB 帧是否停滞，
用于处理拔线时未及时上报 FunctionFS 事件的控制器。

FIDO 模式下，主机挂起 HID 时也可能停止发送 USB 帧。收到 `SUSPEND`、`DISABLE`
或发现帧号停滞后，管理器先等待总线恢复（默认 2 秒）。超时后，只有
`/sys/class/power_supply/epass-bmc/status` 连续 4.5 秒为 `Discharging` 才回到 greeter。
外电仍在、读数未知或读取失败时保留 FIDO 并继续检查。收到 `ENABLE` 或 `RESUME`
会清除待确认状态。此接口来自 BMC 和内核轮询，快速拔插可能不会重新弹出选单。

## 管理 APP 模式的文件上传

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
