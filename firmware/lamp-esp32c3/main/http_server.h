// http_server.h — HTTP API + WebSocket 推送 + 静态资源服务
#pragma once
#include <stdbool.h>

bool http_server_start(void);
// 请求一次状态广播：仅置标志，可在任意任务（UI/HTTP 回调）调用，不做 send。
void http_ws_broadcast_state(void);
// 真正执行待处理的广播：只在主循环任务调用一次/周期，避免跨任务帧交错与持锁阻塞。
void http_ws_service(void);
