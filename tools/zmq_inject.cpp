// 向 LLM 的 6666 端口注入一段文本，模拟 voice 的识别结果
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zmq.h>

int main(int argc, char **argv)
{
    const char *addr = "tcp://localhost:6666";
    const char *msg = (argc > 1) ? argv[1] : "你好";
    int timeout_ms = 10000;

    void *ctx = zmq_ctx_new();
    void *sock = zmq_socket(ctx, ZMQ_REQ);
    if (zmq_connect(sock, addr) != 0)
    {
        printf("connect failed: %s\n", zmq_strerror(zmq_errno()));
        return 1;
    }
    zmq_setsockopt(sock, ZMQ_RCVTIMEO, &timeout_ms, sizeof(timeout_ms));
    zmq_setsockopt(sock, ZMQ_SNDTIMEO, &timeout_ms, sizeof(timeout_ms));

    if (zmq_send(sock, msg, strlen(msg), 0) < 0)
    {
        printf("send failed: %s\n", zmq_strerror(zmq_errno()));
        return 1;
    }

    char buf[1024];
    int n = zmq_recv(sock, buf, sizeof(buf) - 1, 0);
    if (n < 0)
    {
        printf("recv failed/timeout: %s\n", zmq_strerror(zmq_errno()));
        return 2;
    }
    buf[n] = '\0';
    printf("LLM ack: %s\n", buf);
    zmq_close(sock);
    zmq_ctx_term(ctx);
    return 0;
}
