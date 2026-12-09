#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "rlog.h"
#include "hz_web.h"   /* 由 tools/webheader.py 从 web/index.html 生成 */

/* 回收查询服务：前端按 HTTP 接口看每一轮回收了多少。零第三方依赖，
 * 直接读 rlog 写的 sqlite（或 CSV）回收表；根路径 / 内嵌返回单页监控
 * 前端（web/index.html 编译进二进制，离线可用）。
 *
 * 接口：
 *   GET /                     监控前端页面（HTML，轮询下面的 JSON 接口）
 *   GET /summary              总轮数、累计回收、后端类型
 *   GET /rounds               最近 50 轮（?limit=N 调整，最多 1000）
 *   GET /rounds?from=<round>  指定轮次之后的记录
 *   GET /health               存活探针
 *
 * 用法：hz_srv <db 路径> [端口，默认 8080]
 *       hz_srv --cli <db 路径>   不开服务，直接打印全表后退出
 */

#define DEFAULT_LIMIT 50
#define MAX_LIMIT 1000
#define LISTEN_BACKLOG 16

static void send_all(int fd, const char *s) {
    size_t len = strlen(s), off = 0;
    while (off < len) {
        ssize_t n = send(fd, s + off, len - off, 0);
        if (n <= 0) return;
        off += (size_t)n;
    }
}

static void send_bytes(int fd, const unsigned char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, 0);
        if (n <= 0) return;
        off += (size_t)n;
    }
}

/* 通用响应：reason/ctype/body 全部显式给出，HTML 前端与 JSON 接口共用。 */
static void send_response(int fd, int code, const char *reason,
                          const char *ctype, const unsigned char *body, size_t len) {
    char header[320];
    snprintf(header, sizeof header,
             "HTTP/1.1 %d %s\r\n"
             "Content-Type: %s\r\n"
             "Content-Length: %zu\r\n"
             "Connection: close\r\n\r\n",
             code, reason, ctype, len);
    send_all(fd, header);
    send_bytes(fd, body, len);
}

static void respond(int fd, int code, const char *body) {
    const char *reason = code == 200 ? "OK" : code == 204 ? "No Content"
                       : code == 400 ? "Bad Request" : code == 404 ? "Not Found"
                       : "Internal Server Error";
    send_response(fd, code, reason, "application/json; charset=utf-8",
                  (const unsigned char *)body, strlen(body));
}

/* 内嵌前端页面（字节数组来自生成的 hz_web.h，UTF-8）。 */
static void respond_index(int fd) {
    send_response(fd, 200, "OK", "text/html; charset=utf-8",
                  HZ_WEB_INDEX, HZ_WEB_INDEX_LEN);
}

static void handle_summary(int fd, rlog_t *r) {
    /* 聚合在回收表后端完成，长稳压测后表可达数百万行，不能整表读入内存。 */
    uint64_t rounds = 0, max_round = 0, reclaimed = 0;
    rlog_summary(r, &rounds, &max_round, &reclaimed);
    char body[512];
    snprintf(body, sizeof body,
             "{\"rounds\":%llu,\"max_round\":%llu,\"total_reclaimed\":%llu,"
             "\"backend\":\"%s\"}\n",
             (unsigned long long)rounds, (unsigned long long)max_round,
             (unsigned long long)reclaimed, rlog_backend(r));
    respond(fd, 200, body);
}

static void handle_rounds(int fd, rlog_t *r, const char *query) {
    int limit = DEFAULT_LIMIT;
    long from = -1;
    if (query) {
        const char *l = strstr(query, "limit=");
        if (l) { limit = atoi(l + 6); if (limit < 1) limit = 1; if (limit > MAX_LIMIT) limit = MAX_LIMIT; }
        const char *f = strstr(query, "from=");
        if (f) from = atol(f + 5);
    }
    /* 过滤与尾部截取由 rlog 在库内完成（sqlite 的 WHERE/ORDER BY/LIMIT），
     * 返回升序的最新若干轮；CSV 回退后端在 rlog 内全量扫描后切片。 */
    rlog_row_t *rows = NULL;
    int n = rlog_query_rounds(r, limit, from, &rows);
    if (n < 0) n = 0;

    size_t cap = (size_t)n * 256 + 64;
    char *body = malloc(cap);
    if (!body) { free(rows); respond(fd, 500, "{\"error\":\"out of memory\"}\n"); return; }
    size_t used = 0;
    used += (size_t)snprintf(body + used, cap - used, "[");
    for (int i = 0; i < n; i++) {
        const rlog_row_t *w = &rows[i];
        used += (size_t)snprintf(body + used, cap - used,
            "%s{\"round\":%llu,\"ts\":%.3f,\"thread_id\":%d,\"scanned\":%d,"
            "\"reclaimed\":%d,\"busy\":%d,\"total\":%llu}",
            i == 0 ? "" : ",",
            (unsigned long long)w->round, w->ts, w->thread_id, w->scanned,
            w->reclaimed, w->busy, (unsigned long long)w->total);
    }
    used += (size_t)snprintf(body + used, cap - used, "]\n");
    respond(fd, 200, body);
    free(body);
    free(rows);
}

static void handle_request(int fd, rlog_t *r, char *req) {
    char method[16], path[256], proto[16];
    if (sscanf(req, "%15s %255s %15s", method, path, proto) != 3) {
        respond(fd, 400, "{\"error\":\"bad request\"}\n");
        return;
    }
    char *query = strchr(path, '?');
    if (query) *query++ = '\0';
    if (!strcmp(path, "/") || !strcmp(path, "/index.html"))
        respond_index(fd);                       /* 内嵌前端单页 */
    else if (!strcmp(path, "/favicon.ico"))
        respond(fd, 204, "");                    /* 无图标，安静返回 */
    else if (!strcmp(path, "/health"))
        respond(fd, 200, "{\"status\":\"ok\"}\n");
    else if (!strcmp(path, "/summary"))
        handle_summary(fd, r);
    else if (!strcmp(path, "/rounds"))
        handle_rounds(fd, r, query);
    else
        respond(fd, 404, "{\"error\":\"unknown path; use /, /summary, /rounds, /health\"}\n");
}

static int serve(const char *dbpath, int port) {
    signal(SIGPIPE, SIG_IGN);
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons((unsigned short)port),
    };
    if (bind(lfd, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("bind"); return 1; }
    if (listen(lfd, LISTEN_BACKLOG) < 0) { perror("listen"); return 1; }
    printf("hz_srv: 监听 0.0.0.0:%d，回收表 %s（后端打开时确定）\n", port, dbpath);

    for (;;) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) continue;
        /* 每个连接重新打开一次库：内部工具流量低，换来无共享状态、WAL 下能看到新数据 */
        rlog_t *r = rlog_open(dbpath);
        if (!r) { respond(cfd, 500, "{\"error\":\"cannot open recycle log\"}\n"); close(cfd); continue; }
        char buf[4096] = {0};
        ssize_t n = recv(cfd, buf, sizeof buf - 1, 0);
        if (n > 0) handle_request(cfd, r, buf);
        else respond(cfd, 400, "{\"error\":\"empty request\"}\n");
        rlog_close(r);
        close(cfd);
    }
}

static int cli_dump(const char *dbpath) {
    rlog_t *r = rlog_open(dbpath);
    if (!r) { fprintf(stderr, "打不开回收表 %s\n", dbpath); return 1; }
    rlog_row_t *rows = NULL;
    int n = rlog_all(r, &rows);
    printf("%-8s %-12s %-8s %-9s %-10s %-6s %-10s\n",
           "round", "ts", "thread", "scanned", "reclaimed", "busy", "total");
    for (int i = 0; i < n; i++)
        printf("%-8llu %-12.3f %-8d %-9d %-10d %-6d %-10llu\n",
               (unsigned long long)rows[i].round, rows[i].ts, rows[i].thread_id,
               rows[i].scanned, rows[i].reclaimed, rows[i].busy,
               (unsigned long long)rows[i].total);
    printf("后端=%s 共 %d 轮，累计回收 %llu\n",
           rlog_backend(r), n, (unsigned long long)rlog_total_reclaimed(r));
    free(rows);
    rlog_close(r);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[1], "--cli")) return cli_dump(argv[2]);
    if (argc < 2) {
        fprintf(stderr, "用法: %s <db 路径> [端口，默认 8080]；%s --cli <db 路径>\n",
                argv[0], argv[0]);
        return 1;
    }
    int port = argc >= 3 ? atoi(argv[2]) : 8080;
    if (port <= 0 || port > 65535) port = 8080;
    return serve(argv[1], port);
}
