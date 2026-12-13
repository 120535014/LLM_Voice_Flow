# 调试工具

用于在不接麦克风的情况下验证 LLM → TTS 链路。

## 编译

```bash
g++ -O2 -o zmq_inject zmq_inject.cpp -lzmq
g++ -O2 -o zmq_handshake zmq_handshake.cpp -lzmq
```

## 用法

TTS 的主循环要求先收到 voice 在 6677 端口的 `block` 握手，才会去读 7777。
因此注入文本前必须先发握手，否则 LLM 侧会一直等 TTS 回执，直到 5 秒超时。

```bash
./zmq_handshake &                # 模拟 voice 握手，并等待播放结束回执
./zmq_inject "你好，你是谁？"     # 向 LLM（6666）注入文本
tail -f ~/logs/tts.log           # 观察 TTS 收到的文本与合成情况
```

握手工具打印 `reply: [tts -> voice]play end success` 即表示本轮播放完成。
