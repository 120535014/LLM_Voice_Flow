// 模拟 voice 向 TTS 的 6677 发送 "block" 握手，并等待播放结束回执
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zmq.h>

int main(int argc, char **argv)
{
    const char *addr = (argc > 1) ? argv[1] : "tcp://localhost:6677";
    const char *msg = (argc > 2) ? argv[2] : "block";
    int timeout_ms = (argc > 3) ? atoi(argv[3]) : 120000;

    void *ctx = zmq_ctx_new();
    void *sock = zmq_socket(ctx, ZMQ_REQ);
    int rc = zmq_connect(sock, addr);
    if (rc != 0)
    {
        printf("connect failed: %s\n", zmq_strerror(zmq_errno()));
        return 1;
    }
    zmq_setsockopt(sock, ZMQ_RCVTIMEO, &timeout_ms, sizeof(timeout_ms));
    zmq_setsockopt(sock, ZMQ_SNDTIMEO, &timeout_ms, sizeof(timeout_ms));

    printf("send: %s\n", msg);
    fflush(stdout);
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
    printf("reply: %s\n", buf);
    zmq_close(sock);
    zmq_ctx_term(ctx);
    return 0;
}
