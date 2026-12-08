# usb_aio_handler

USB FunctionFS 管理器。greeter 收到主机的 `ENABLE` 事件后，启用上次选择的模式，
同时询问是否切换。首次连接时直接显示模式选择。选择保存在 `/root/.epass/epass_usb_mode`。
`usbaioctl menu` 可直接打开选单，拔线时选择会在下次连接时生效。
FunctionFS 判断主机枚举。支持 `/sys/class/udc/<udc>/frame_number` 的内核也检测 USB 帧是否停滞，
用于处理拔线时未及时上报 FunctionFS 事件的控制器。

运行主机端状态机回归测试：

```sh
(
    test_bin=$(mktemp) || exit
    trap 'unlink "$test_bin"' EXIT
    cc -D_GNU_SOURCE -std=c11 -Wall -Wextra -Werror -Isrc \
        tests/test_manager.c src/aio_log.c src/ctl_sock.c -o "$test_bin" && "$test_bin"
)
```
