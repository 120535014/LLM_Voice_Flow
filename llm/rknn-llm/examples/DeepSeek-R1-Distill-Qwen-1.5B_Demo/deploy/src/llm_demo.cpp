// Copyright (c) 2024 by Rockchip Electronics Co., Ltd. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// 说明：本文件在原 demo 基础上做了三处改动
//   1. 流式思考链过滤：丢弃 </think> 之前的全部内容（修复原 extract_after_think 逻辑写反的问题）
//   2. 保留标点符号送入 TTS（原先会把 ，。！？ 等全部删掉，语调会很平）
//   3. 生成参数与 chat template 可通过环境变量调整，适配 Qwen3 等非 DeepSeek 模型

#include <string.h>
#include <unistd.h>
#include <string>
#include "rkllm.h"
#include <fstream>
#include <iostream>
#include <csignal>
#include <vector>
#include <set>
#include "ZmqServer.h"
#include "ZmqClient.h"
#include <cwchar>
#include <locale>
#include <clocale>
#include <cstdlib>
#include <codecvt>
#include <memory>
#include <stdexcept>

using namespace std;
LLMHandle llmHandle = nullptr;

zmq_component::ZmqServer server;

// ------------------------------------------------------------------
// 可调参数（环境变量）
//   LLM_MAX_NEW_TOKENS  单次最多生成 token 数，默认 512
//   LLM_MAX_CONTEXT     上下文长度，默认 2048（不要超过模型自带上下文）
//   LLM_ENABLE_THINKING 1=允许模型输出思考链（Qwen3 思考模式），默认 0 关闭
//   LLM_REQUIRE_THINK_END 1=必须等到 </think> 出现才开始朗读（适用于必然输出思考链的模型，
//                       如 DeepSeek-R1-Distill；这类模型的模板可能已自动打开思考块，
//                       输出里不会出现 <think>）。默认 0
//   LLM_HINT            追加在用户输入前的简短指令，约束回答风格
//   LLM_CHAT_TEMPLATE   qwen3=强制使用 Qwen3 的对话模板（会关闭运行时自动模板解析）；
//                       其它值或未设置=用模型自带模板（推荐）
// ------------------------------------------------------------------
static int getenv_int(const char *name, int def_val)
{
    const char *v = getenv(name);
    return (v && *v) ? atoi(v) : def_val;
}

static bool getenv_bool(const char *name, bool def_val)
{
    const char *v = getenv(name);
    if (!v || !*v) return def_val;
    return (strcmp(v, "1") == 0 || strcmp(v, "true") == 0 || strcmp(v, "TRUE") == 0);
}

static std::string getenv_str(const char *name, const char *def_val)
{
    const char *v = getenv(name);
    return (v && *v) ? std::string(v) : std::string(def_val);
}

static int         CFG_MAX_NEW_TOKENS  = getenv_int("LLM_MAX_NEW_TOKENS", 512);
static int         CFG_MAX_CONTEXT     = getenv_int("LLM_MAX_CONTEXT", 2048);
static bool        CFG_ENABLE_THINKING = getenv_bool("LLM_ENABLE_THINKING", false);
static bool        CFG_REQUIRE_THINK_END = getenv_bool("LLM_REQUIRE_THINK_END", false);
static std::string CFG_HINT           = getenv_str("LLM_HINT",
    "你是一个语音助手，请用简短、口语化的中文回答，尽量不超过三句话。");
static std::string CFG_CHAT_TEMPLATE  = getenv_str("LLM_CHAT_TEMPLATE", "auto");

// ------------------------------------------------------------------
// TTS 连接（带超时 + 失败重连）
//   TTS 侧要求先收到 voice 在 6677 的握手才会读取 7777，
//   若握手缺失，同步 request 会永久阻塞，所以这里必须设超时。
// ------------------------------------------------------------------
static std::unique_ptr<zmq_component::ZmqClient> g_tts_client;
static int CFG_TTS_TIMEOUT_MS = getenv_int("LLM_TTS_TIMEOUT_MS", 5000);

static void reset_tts_client()
{
    g_tts_client.reset(new zmq_component::ZmqClient("tcp://localhost:7777"));
    g_tts_client->setTimeout(CFG_TTS_TIMEOUT_MS);
}

static bool send_to_tts(const std::string &msg)
{
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        try
        {
            if (!g_tts_client)
            {
                reset_tts_client();
            }
            std::string response = g_tts_client->request(msg);
            std::cout << "[tts -> llm] received : " << response << std::endl;
            return true;
        }
        catch (const std::exception &e)
        {
            std::cerr << "[tts] 发送失败（" << e.what() << "），重建连接重试" << std::endl;
            g_tts_client.reset(); // REQ 套接字超时后状态错乱，必须重建
        }
    }
    return false;
}

// 句子切分字符：遇到这些字符就把已生成的内容送去 TTS
static const std::set<wchar_t> split_chars = {
    L'：',
    L'，',
    L'。',
    L'\n',
    L'；',
    L'！',
    L'？'
};

// ------------------------------------------------------------------
// 流式思考链过滤
//   g_raw  : 本轮模型完整输出（含思考链）
//   g_sent : 已经送进 TTS 的字符数
//   规则   : 只把最后一个 </think> 之后的内容送去 TTS；
//            若出现 <think> 但还没结束，则什么都不发；
//            若全程没有思考标签，则全部内容都发。
// ------------------------------------------------------------------
static std::wstring g_raw;
static size_t g_sent = 0;

static const std::wstring THINK_OPEN  = L"<think>";
static const std::wstring THINK_CLOSE = L"</think>";

static size_t safe_begin(bool final_flush)
{
    size_t close_pos = g_raw.rfind(THINK_CLOSE);
    if (close_pos != std::wstring::npos)
    {
        return close_pos + THINK_CLOSE.length();
    }
    if (g_raw.find(THINK_OPEN) != std::wstring::npos)
    {
        return g_raw.length(); // 思考块未闭合，暂无可朗读内容
    }
    if (CFG_REQUIRE_THINK_END && !final_flush)
    {
        return g_raw.length(); // 等待思考结束标记（模型模板可能已自动打开思考块）
    }
    return 0; // 非思考型输出，全部可读
}

// 只去掉 Markdown 噪声，保留标点（标点有助于 TTS 断句与语调）
static std::wstring clean_for_tts(const std::wstring &input)
{
    std::wstring out;
    for (wchar_t c : input)
    {
        if (c == L'*' || c == L'#' || c == L'`' || c == L'~' || c == L'_')
            continue;
        if (c == L'\r' || c == L'\t' || c == L'\n')
        {
            out += L' ';
            continue;
        }
        out += c;
    }
    // 去掉首尾空白，避免把纯换行/空格当成一句话发给 TTS
    size_t b = out.find_first_not_of(L" \u3000");
    if (b == std::wstring::npos)
    {
        return L"";
    }
    size_t e = out.find_last_not_of(L" \u3000");
    return out.substr(b, e - b + 1);
}

static std::wstring utf8_to_wstring(const std::string &str)
{
    std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
    return converter.from_bytes(str);
}

static std::string wstring_to_utf8(const std::wstring &str)
{
    std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
    return converter.to_bytes(str);
}

// 把当前可朗读的新增内容送去 TTS；force=true 时发送剩余全部并附带 END 标记
static void flush_to_tts(bool force)
{
    size_t begin = safe_begin(force);
    if (g_sent < begin)
    {
        g_sent = begin; // 跳过思考链
    }
    if (g_sent >= g_raw.length())
    {
        return;
    }

    std::wstring pending = g_raw.substr(g_sent);
    size_t cut = std::wstring::npos;
    for (size_t i = 0; i < pending.length(); ++i)
    {
        if (split_chars.count(pending[i]))
        {
            cut = i + 1;
        }
    }
    if (cut == std::wstring::npos && !force)
    {
        return; // 还没凑够一句
    }

    std::wstring piece = (cut == std::wstring::npos) ? pending : pending.substr(0, cut);
    g_sent += piece.length();

    std::wstring text = clean_for_tts(piece);
    if (text.empty())
    {
        return;
    }

    std::string response_str = wstring_to_utf8(text);
    if (force)
    {
        response_str += " END";
    }
    auto response = send_to_tts(response_str);
    (void)response;
}

void exit_handler(int signal)
{
    if (llmHandle != nullptr)
    {
        {
            cout << "程序即将退出" << endl;
            LLMHandle _tmp = llmHandle;
            llmHandle = nullptr;
            rkllm_destroy(_tmp);
        }
    }
    exit(signal);
}

int callback(RKLLMResult *result, void *userdata, LLMCallState state)
{
    if (state == RKLLM_RUN_FINISH)
    {
        size_t before = g_sent;
        flush_to_tts(true);
        if (g_sent == before)
        {
            send_to_tts("END");
        }
        g_raw.clear();
        g_sent = 0;
        printf("\n");
    }
    else if (state == RKLLM_RUN_ERROR)
    {
        printf("\\run error\n");
    }
    else if (state == RKLLM_RUN_NORMAL)
    {
        if (result->last_hidden_layer.embd_size != 0 && result->last_hidden_layer.num_tokens != 0)
        {
            int data_size = result->last_hidden_layer.embd_size * result->last_hidden_layer.num_tokens * sizeof(float);
            printf("\ndata_size:%d", data_size);
            std::ofstream outFile("last_hidden_layer.bin", std::ios::binary);
            if (outFile.is_open())
            {
                outFile.write(reinterpret_cast<const char *>(result->last_hidden_layer.hidden_states), data_size);
                outFile.close();
                std::cout << "Data saved to output.bin successfully!" << std::endl;
            }
            else
            {
                std::cerr << "Failed to open output.bin" << std::endl;
            }
        }

        printf("%s", result->text);

        // 累积原始输出，再由 flush_to_tts 决定哪些内容可以朗读
        g_raw += utf8_to_wstring(result->text);
        flush_to_tts(false);
    }

    return 0;
}

void Init(const string &model_path)
{
    RKLLMParam param = rkllm_createDefaultParam();
    param.model_path = model_path.c_str();

    param.top_k = 1;
    param.top_p = 0.95;
    param.temperature = 0.8;
    param.repeat_penalty = 1.1;
    param.frequency_penalty = 0.0;
    param.presence_penalty = 0.0;

    param.max_new_tokens = CFG_MAX_NEW_TOKENS;
    param.max_context_len = CFG_MAX_CONTEXT;
    param.skip_special_token = true;
    param.extend_param.base_domain_id = 0;
    param.extend_param.embed_flash = 1;
    param.extend_param.enabled_cpus_num = 2;
    param.extend_param.enabled_cpus_mask = CPU0 | CPU2;

    printf("cfg: max_new_tokens=%d max_context_len=%d enable_thinking=%d require_think_end=%d chat_template=%s\n",
           CFG_MAX_NEW_TOKENS, CFG_MAX_CONTEXT, (int)CFG_ENABLE_THINKING,
           (int)CFG_REQUIRE_THINK_END, CFG_CHAT_TEMPLATE.c_str());

    RKLLMCallback cb;
    memset(&cb, 0, sizeof(RKLLMCallback));
    cb.result_callback = callback;
    cb.result_userdata = nullptr;

    int ret = rkllm_init(&llmHandle, &param, &cb);
    if (ret == 0)
    {
        printf("rkllm init success\n");
    }
    else
    {
        printf("rkllm init failed\n");
        exit_handler(-1);
    }
}

void receive_asr_data_and_process()
{
    RKLLMInferParam rkllm_infer_params;
    memset(&rkllm_infer_params, 0, sizeof(RKLLMInferParam));

    rkllm_infer_params.mode = RKLLM_INFER_GENERATE;
    rkllm_infer_params.keep_history = 0;

    // 默认使用模型自带的 chat template；需要时可强制指定 Qwen3 模板
    if (CFG_CHAT_TEMPLATE == "qwen3")
    {
        rkllm_set_chat_template(llmHandle, "",
                                "<|im_start|>user\n",
                                "<|im_end|>\n<|im_start|>assistant\n");
    }

    RKLLMInput rkllm_input;

    while (true)
    {
        std::string input_str;

        rkllm_input.input_type = RKLLM_INPUT_PROMPT;
        input_str = server.receive();
        std::cout << "[voice -> llm] received: " << input_str << std::endl;
        server.send("llm sucess reply !!!");

        // 拼装送给模型的提示词
        std::string prompt = input_str;
        if (!CFG_HINT.empty())
        {
            prompt = CFG_HINT + "\n" + prompt;
        }
        rkllm_input.role = "user";
        rkllm_input.enable_thinking = CFG_ENABLE_THINKING;
        rkllm_input.prompt_input = (char *)prompt.c_str();

        // 每轮重置思考链过滤状态
        g_raw.clear();
        g_sent = 0;

        rkllm_run(llmHandle, &rkllm_input, &rkllm_infer_params, NULL);
    }
}

int main(int argc, char **argv)
{
    setlocale(LC_ALL, "en_US.UTF-8");

    if (argc < 2)
    {
        std::cerr << "Usage: " << argv[0] << " model_path\n";
        return 1;
    }

    signal(SIGINT, exit_handler);
    printf("rkllm init start\n");

    Init(argv[1]);

    receive_asr_data_and_process();

    rkllm_destroy(llmHandle);

    return 0;
}
