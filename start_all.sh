#!/bin/bash
# =====================================================================
# LLM_Voice_Flow 一键启动脚本（RK3576 / lubancat）
# 用法: ./start_all.sh [start|stop|restart|status]
#   start   按 TTS -> LLM -> voice 顺序启动（默认）
#   stop    停止三个模块
#   restart 先停后启
#   status  查看运行状态与端口
# 日志: ~/logs/{tts,llm,voice}.log
# =====================================================================

set -u

ROOT="$HOME/work/LLM_Voice_Flow"
LOG_DIR="$HOME/logs"

TTS_DIR="$ROOT/tts/build"
TTS_BIN="$TTS_DIR/tts_server"
TTS_MODEL="$ROOT/tts/models/single_speaker_fast.bin"

LLM_DIR="$ROOT/llm/rknn-llm/examples/DeepSeek-R1-Distill-Qwen-1.5B_Demo/deploy/build"
LLM_BIN="$LLM_DIR/llm_demo"
LLM_MODEL="$ROOT/llm/models/DeepSeek-R1-Distill-Qwen-1.5B_w4a16_RK3576.rkllm"

VOICE_DIR="$ROOT/voice/models"
VOICE_BIN="$ROOT/voice/sherpa-onnx/build/bin/sherpa-onnx-microphone-test1"
ASR="$VOICE_DIR/sherpa-onnx-streaming-zipformer-small-bilingual-zh-en-2023-02-16"

PROC_TTS="tts_server"
PROC_LLM="llm_demo"
PROC_VOICE="sherpa-onnx-microphone-test1"

is_running() { pgrep -f "$1" > /dev/null; }

wait_port() {
    local port=$1 timeout=${2:-30} i=0
    while [ $i -lt $timeout ]; do
        if ss -tln 2>/dev/null | grep -q ":$port "; then return 0; fi
        sleep 1
        i=$((i + 1))
    done
    return 1
}

check_files() {
    local missing=0 f
    for f in "$TTS_BIN" "$TTS_MODEL" "$LLM_BIN" "$LLM_MODEL" "$VOICE_BIN" \
             "$ASR/tokens.txt" "$ASR/encoder-epoch-99-avg-1.int8.onnx" \
             "$ASR/decoder-epoch-99-avg-1.onnx" "$ASR/joiner-epoch-99-avg-1.int8.onnx"; do
        if [ ! -e "$f" ]; then
            echo "[错误] 缺少文件: $f"
            missing=1
        fi
    done
    return $missing
}

start_tts() {
    if is_running "$PROC_TTS"; then
        echo "[TTS]   已在运行 (PID $(pgrep -f "$PROC_TTS" | tr '\n' ' '))"
        return 0
    fi
    cd "$TTS_DIR" || return 1
    nohup setsid taskset -c 4,5 "$TTS_BIN" "$TTS_MODEL" \
        > "$LOG_DIR/tts.log" 2>&1 < /dev/null &
    echo "[TTS]   已启动 PID $!，等待端口 7777/6677 ..."
    if wait_port 7777 20 && wait_port 6677 10; then
        echo "[TTS]   就绪"
    else
        echo "[TTS]   端口未就绪，请查看 $LOG_DIR/tts.log"
        return 1
    fi
}

start_llm() {
    if is_running "$PROC_LLM"; then
        echo "[LLM]   已在运行 (PID $(pgrep -f "$PROC_LLM" | tr '\n' ' '))"
        return 0
    fi
    cd "$LLM_DIR" || return 1
    nohup setsid "$LLM_BIN" "$LLM_MODEL" \
        > "$LOG_DIR/llm.log" 2>&1 < /dev/null &
    echo "[LLM]   已启动 PID $!，加载模型中（可能需要 20-40 秒）..."
    if wait_port 6666 60; then
        echo "[LLM]   就绪"
    else
        echo "[LLM]   端口未就绪，请查看 $LOG_DIR/llm.log"
        return 1
    fi
}

start_voice() {
    if is_running "$PROC_VOICE"; then
        echo "[voice] 已在运行 (PID $(pgrep -f "$PROC_VOICE" | tr '\n' ' '))"
        return 0
    fi
    cd "$VOICE_DIR" || return 1
    nohup setsid taskset -c 0,1 "$VOICE_BIN" \
        --tokens="$ASR/tokens.txt" \
        --encoder="$ASR/encoder-epoch-99-avg-1.int8.onnx" \
        --decoder="$ASR/decoder-epoch-99-avg-1.onnx" \
        --joiner="$ASR/joiner-epoch-99-avg-1.int8.onnx" \
        > "$LOG_DIR/voice.log" 2>&1 < /dev/null &
    echo "[voice] 已启动 PID $!"
    sleep 5
    if is_running "$PROC_VOICE"; then
        echo "[voice] 就绪，开始采集麦克风"
    else
        echo "[voice] 启动失败，请查看 $LOG_DIR/voice.log"
        return 1
    fi
}

do_start() {
    mkdir -p "$LOG_DIR"
    echo "===== 启动 LLM_Voice_Flow ====="
    if ! check_files; then
        echo "[错误] 依赖文件不完整，已中止启动"
        exit 1
    fi
    start_tts || exit 1
    start_llm || exit 1
    start_voice || exit 1
    echo
    do_status
    echo
    echo "现在可以对着板卡麦克风说话。查看日志: tail -f $LOG_DIR/llm.log"
}

do_stop() {
    echo "===== 停止 LLM_Voice_Flow ====="
    for p in "$PROC_VOICE" "$PROC_LLM" "$PROC_TTS"; do
        if is_running "$p"; then
            pkill -f "$p"
            echo "[停止] $p"
        else
            echo "[跳过] $p 未运行"
        fi
    done
    sleep 2
    do_status
}

do_status() {
    echo "===== 运行状态 ====="
    for item in "TTS:$PROC_TTS" "LLM:$PROC_LLM" "voice:$PROC_VOICE"; do
        name=${item%%:*}
        proc=${item#*:}
        if is_running "$proc"; then
            printf "%-6s 运行中  PID %s\n" "$name" "$(pgrep -f "$proc" | tr '\n' ' ')"
        else
            printf "%-6s 未运行\n" "$name"
        fi
    done
    echo "--- 端口 ---"
    for port in 7777 6677 6666; do
        if ss -tln 2>/dev/null | grep -q ":$port "; then
            echo "$port 监听中"
        else
            echo "$port 未监听"
        fi
    done
}

case "${1:-start}" in
    start)   do_start ;;
    stop)    do_stop ;;
    restart) do_stop; echo; do_start ;;
    status)  do_status ;;
    *)
        echo "用法: $0 [start|stop|restart|status]"
        exit 1
        ;;
esac
