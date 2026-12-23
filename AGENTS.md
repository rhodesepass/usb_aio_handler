## 分支与提交

**`usb_aio_handler` 的 ePass Next 开发、提交和推送统一使用 `dev/eprv/fix`。** 此例外适用于该仓库的所有工作树，优先于通用分支命名规则。禁止创建或推送 `dev/epn/fix`，也不得将现有分支改为该名称。提交和推送前运行 `git status -sb`，确认本地 `dev/eprv/fix` 跟踪 `origin/dev/eprv/fix`。

F1C 使用 `master`。两个平台的 Buildroot 包各自锁定提交号。不要直接推送到 `eprv` 或 `master`，由用户手动合并。

仓库内维护设备规格、操作说明、测试代码和复现方法。实机记录、调试日志、测量结果、抓包、设备唯一标识和个人绝对路径保存在仓库外。推送前检查暂存内容、提交说明和待推送历史。
