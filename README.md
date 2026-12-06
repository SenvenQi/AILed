# AILed

## 飞书消息如何避免重复回复

AILed 处理飞书 `im.message.receive_v1` 事件中由用户发送的文本。群里的机器人消息会收到成功回执并跳过 AI。用户主动连续发送两条相同文本时，飞书会分配不同的 `message_id`，两条都会正常处理。

设备在消息成功进入总线后记录最近 64 条消息的完整 ID。飞书因回执丢失而重投时，命中记录的消息会再次收到成功回执。分片事件在全部分片拼齐后才发回执。总线暂时无法接收时，设备返回失败回执，由飞书按平台的有限次数重投。

每条 AI 回复都从原消息 ID 生成固定的 `uuid`。即使设备重启或本地记录被替换，飞书也会在同一 `uuid` 的一小时幂等窗口内抑制重复回复。本地记录保存在内存中，超过两层去重范围的延迟投递仍可能再次触发回复。[飞书事件重投说明](https://open.feishu.cn/document/server-docs/event-subscription-guide/overview) · [飞书回复接口](https://open.feishu.cn/document/server-docs/im-v1/message/reply)

## 运行消息回归测试

在 Linux 上准备 C 编译器，并加载 ESP-IDF 5.5.1 的环境，或安装 `pkg-config` 和 `libcjson-dev`。在仓库根目录执行以下命令即可运行测试。

```sh
./tests/run-host-tests.sh
```
