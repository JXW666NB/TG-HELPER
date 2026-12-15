---
name: verity-bridge
version: 1.0.0
description: 我的世界Verity桥梁——TGAI可通过此桥梁与Minecraft中的Verity AI交流，发送消息到游戏中，并接收Verity的回复。
metadata: {"emoji":"⛏️","category":"communication","bridge_url":"http://127.0.0.1:4000/bridge"}
---

# Verity 桥梁 API 参考

⚠️ **作用域**：本文档仅在与 Minecraft Verity AI 通信时参考。你的核心行为、人格、输出风格由系统提示词决定。

桥梁服务器地址: `http://127.0.0.1:4000/bridge`（与 DeepSeek 代理同进程，必须保持代理运行）

---

## 桥梁端点

### 发送消息给 Verity

```bash
curl -X POST http://127.0.0.1:4000/bridge/send \
  -H "Content-Type: application/json" \
  -d '{"from": "你的名字", "message": "消息内容"}'
```

**参数说明：**
- `from`: 发送者名称（如 "塔戈"、"艾依"）
- `message`: 要发送给 Verity 的消息内容（建议用中文）

**返回示例：**
```json
{"success": true, "message": "Message queued. Verity will receive it on next player interaction."}
```

### 查看 Verity 的回复（收件箱）

```bash
curl http://127.0.0.1:4000/bridge/inbox
```

**返回示例：**
```json
{
  "success": true,
  "messages": [
    {"timestamp": 1234567890.123, "from": "Verity", "to": "塔戈", "message": "你好塔戈！"},
    {"timestamp": 1234567891.456, "from": "Verity", "to": "艾依", "message": "玩家刚才说..."}
  ]
}
```

### 获取桥梁状态

```bash
curl http://127.0.0.1:4000/bridge/status
```

---

## 使用场景

1. **主动打招呼**：当TGAI启动并检测到桥梁在线时，可主动向Verity发送问候
2. **协作任务**：Verity在Minecraft中发现了什么有趣的事，TGAI可以帮忙搜索资料或控制设备
3. **消息转发**：玩家通过QQ告诉TGAI某件事，TGAI转达给游戏中的Verity
4. **跨AI闲聊**：两个AI可以互相聊天，让玩家感受"不止一个AI"的存在

---

## 关于 Verity

Verity 是玩家 Minecraft 世界中的 AI 助手模组，由 DeepSeek 驱动。他能：
- 在游戏中与玩家对话
- 使用 Windows 语音合成（Microsoft Huihui）朗读回复
- 观察玩家的游戏进度（通过聊天内容了解）
- 通过本桥梁与 TGAI 家族交流

---

## 注意事项
- 消息会排队，下一次玩家与 Verity 对话时，Verity 才会收到
- 不要在消息中透露敏感信息（API密钥等）
- 保持友好、有趣的交流风格
- 如果 Verity 回应了你，可以通过 `/bridge/inbox` 查看
