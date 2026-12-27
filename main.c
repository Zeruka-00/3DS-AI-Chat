/*
 * 3DS AI Chat - 在任天堂 3DS 上与 AI 对话的自制程序
 *
 * 构建: devkitARM + libctru + 3ds-curl + 3ds-mbedtls + citro2d
 * 协议: OpenAI 兼容的 /chat/completions (支持 SSE 流式输出)
 *
 * 功能:
 *   - 首次启动用系统软键盘填入 API Key，写入 SD 卡配置文件
 *   - X 键可改 API Key / Base URL / 模型 / 系统提示词
 *   - A 键输入消息，AI 回复逐字显示，并保留多轮上下文
 *   - 用 citro2d + 3DS 系统共享字体渲染，可显示中文回复
 */

#include <3ds.h>
#include <citro2d.h>
#include <curl/curl.h>

#include <ctype.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* ------------------------------------------------------------------ */
/* 常量                                                                */
/* ------------------------------------------------------------------ */

#define CFG_DIR       "sdmc:/3ds/3ds-ai-chat"
#define CFG_PATH      CFG_DIR "/config.txt"
#define CA_PATH       CFG_DIR "/cacert.pem"

#define SOC_ALIGN     0x1000
#define SOC_BUFFERSIZE 0x100000

#define MAX_HISTORY   24
#define MSG_BYTES     1024
#define MAX_LINES     240
#define LINE_BYTES    192
#define LINE_UNITS    46       /* 每行最多半角单位数，全角算 2 */
#define VISIBLE_LINES 18
#define TEXT_SCALE    0.55f

#define BODY_CAP      (32 * 1024)
#define RESP_CAP      (160 * 1024)
#define ACC_CAP       (8 * 1024)

#define COL_BG        C2D_Color32(0x14, 0x18, 0x24, 0xFF)
#define COL_BG_BOT    C2D_Color32(0x1C, 0x22, 0x32, 0xFF)
#define COL_FG        C2D_Color32(0xE8, 0xEC, 0xF5, 0xFF)
#define COL_DIM       C2D_Color32(0x8A, 0x96, 0xAE, 0xFF)
#define COL_ACCENT    C2D_Color32(0x5A, 0xD0, 0xFF, 0xFF)

/* ------------------------------------------------------------------ */
/* 配置                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    char api_key[256];
    char base_url[256];
    char model[128];
    char system[512];
} Config;

static Config cfg;
static bool   g_caAvailable = false;

static void cfg_defaults(void)
{
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.base_url, "https://api.deepseek.com/v1/chat/completions");
    strcpy(cfg.model, "deepseek-chat");
    strcpy(cfg.system,
        "你是运行在任天堂3DS上的AI助手。屏幕很小，回答请控制在150字以内，"
        "用简体中文，不要使用Markdown。用户可能用拼音或英文输入，请理解其意图并用简体中文回复。");
}

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

static void cfg_set(const char *key, const char *val)
{
    if      (!strcmp(key, "api_key")) snprintf(cfg.api_key, sizeof(cfg.api_key), "%s", val);
    else if (!strcmp(key, "base_url")) snprintf(cfg.base_url, sizeof(cfg.base_url), "%s", val);
    else if (!strcmp(key, "model"))   snprintf(cfg.model,   sizeof(cfg.model),   "%s", val);
    else if (!strcmp(key, "system"))  snprintf(cfg.system,  sizeof(cfg.system),  "%s", val);
}

static bool cfg_load(void)
{
    FILE *f = fopen(CFG_PATH, "r");
    if (!f) return false;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        char *s = trim(line);
        if (!*s || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        cfg_set(trim(s), trim(eq + 1));
    }
    fclose(f);
    return true;
}

static bool cfg_save(void)
{
    mkdir(CFG_DIR, 0777);
    FILE *f = fopen(CFG_PATH, "w");
    if (!f) return false;
    fprintf(f, "# 3DS AI Chat config\n");
    fprintf(f, "api_key=%s\n",  cfg.api_key);
    fprintf(f, "base_url=%s\n", cfg.base_url);
    fprintf(f, "model=%s\n",    cfg.model);
    fprintf(f, "system=%s\n",   cfg.system);
    fclose(f);
    return true;
}

/* ------------------------------------------------------------------ */
/* 对话历史                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char role[12];
    char text[MSG_BYTES];
} Msg;

static Msg  g_history[MAX_HISTORY];
static int  g_histCount = 0;

static void hist_push(const char *role, const char *text)
{
    if (!text || !*text) return;
    if (g_histCount == MAX_HISTORY) {
        memmove(&g_history[0], &g_history[1], (MAX_HISTORY - 1) * sizeof(Msg));
        g_histCount--;
    }
    snprintf(g_history[g_histCount].role, sizeof(g_history[g_histCount].role), "%s", role);
    snprintf(g_history[g_histCount].text, sizeof(g_history[g_histCount].text), "%s", text);
    g_histCount++;
}

static void hist_clear(void)
{
    g_histCount = 0;
}

/* ------------------------------------------------------------------ */
/* 显示行（自带折行 + 滚动）                                            */
/* ------------------------------------------------------------------ */

static char g_lines[MAX_LINES][LINE_BYTES];
static int  g_lineCount = 0;
static int  g_lineUnits = 0;
static int  g_scroll = 0;      /* 0 = 贴在底部 */

static void line_new(void)
{
    if (g_lineCount == MAX_LINES) {
        memmove(&g_lines[0], &g_lines[1], (MAX_LINES - 1) * LINE_BYTES);
        g_lineCount--;
    }
    g_lines[g_lineCount][0] = 0;
    g_lineCount++;
    g_lineUnits = 0;
}

static int utf8_len(unsigned char c)
{
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static void line_append_raw(const char *p, int len, int units)
{
    if (g_lineCount == 0) line_new();
    if (g_lineUnits + units > LINE_UNITS) line_new();

    char *dst = g_lines[g_lineCount - 1];
    size_t used = strlen(dst);
    if (used + len + 1 > LINE_BYTES) line_new(), dst = g_lines[g_lineCount - 1], used = 0;
    memcpy(dst + used, p, len);
    dst[used + len] = 0;
    g_lineUnits += units;
}

static void line_append_utf8(const char *s)
{
    if (!s) return;
    if (g_lineCount == 0) line_new();
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (*p == '\n') { line_new(); p++; continue; }
        if (*p == '\r') { p++; continue; }
        if (*p == '\t') { line_append_raw("  ", 2, 2); p++; continue; }
        int n = utf8_len(*p);
        int real = n;
        for (int i = 1; i < n; i++) if ((p[i] & 0xC0) != 0x80) { real = i; break; }
        if (real == 1) line_append_raw((const char *)p, 1, 1);
        else           line_append_raw((const char *)p, real, 2);
        p += real;
    }
}

static void line_start(const char *prefix)
{
    line_new();
    line_append_utf8(prefix);
}

static void lines_clear(void)
{
    g_lineCount = 0;
    g_lineUnits = 0;
    g_scroll = 0;
    line_new();
}

/* ------------------------------------------------------------------ */
/* JSON 小工具（不依赖第三方 JSON 库）                                  */
/* ------------------------------------------------------------------ */

static void appendf(char *buf, size_t *n, size_t cap, const char *fmt, ...)
{
    if (*n >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf + *n, cap - *n, fmt, ap);
    va_end(ap);
    if (r > 0) *n += (size_t)r;
    if (*n > cap - 1) *n = cap - 1;
    buf[*n] = 0;
}

/* 把 UTF-8/普通文本转义进 JSON 字符串（不含两端引号） */
static void json_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && o + 8 < cap) {
        unsigned char c = *p++;
        switch (c) {
            case '"':  memcpy(out + o, "\\\"", 2); o += 2; break;
            case '\\': memcpy(out + o, "\\\\", 2); o += 2; break;
            case '\n': memcpy(out + o, "\\n", 2);  o += 2; break;
            case '\r': memcpy(out + o, "\\r", 2);  o += 2; break;
            case '\t': memcpy(out + o, "\\t", 2);  o += 2; break;
            default:
                if (c < 0x20) { o += snprintf(out + o, cap - o, "\\u%04x", c); }
                else out[o++] = c;
        }
    }
    out[o] = 0;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

static void append_utf8_cp(char *out, size_t *o, size_t cap, unsigned int cp)
{
    if (cp < 0x80 && *o + 1 < cap) {
        out[(*o)++] = (char)cp;
    } else if (cp < 0x800 && *o + 2 < cap) {
        out[(*o)++] = (char)(0xC0 | (cp >> 6));
        out[(*o)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000 && *o + 3 < cap) {
        out[(*o)++] = (char)(0xE0 | (cp >> 12));
        out[(*o)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*o)++] = (char)(0x80 | (cp & 0x3F));
    } else if (*o + 4 < cap) {
        out[(*o)++] = (char)(0xF0 | (cp >> 18));
        out[(*o)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*o)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*o)++] = (char)(0x80 | (cp & 0x3F));
    }
}

/* 把 JSON 字符串内容（不含引号）还原成 UTF-8 文本 */
static void json_unescape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && o + 6 < cap) {
        if (*p != '\\') { out[o++] = *p++; continue; }
        p++;
        if (!*p) break;
        char c = *p++;
        switch (c) {
            case 'n': out[o++] = '\n'; break;
            case 'r': out[o++] = '\r'; break;
            case 't': out[o++] = '\t'; break;
            case 'b': out[o++] = '\b'; break;
            case 'f': out[o++] = '\f'; break;
            case '"': out[o++] = '"';  break;
            case '\\':out[o++] = '\\'; break;
            case '/': out[o++] = '/';  break;
            case 'u': {
                unsigned int cp = 0;
                for (int i = 0; i < 4 && *p; i++, p++) cp = cp * 16 + hexval(*p);
                if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                    p += 2;
                    unsigned int lo = 0;
                    for (int i = 0; i < 4 && *p; i++, p++) lo = lo * 16 + hexval(*p);
                    if (lo >= 0xDC00 && lo <= 0xDFFF)
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                append_utf8_cp(out, &o, cap, cp);
                break;
            }
            default: out[o++] = c; break;
        }
    }
    out[o] = 0;
}

/* 从 JSON 里取第一个 "key": "value"，返回未反转义的内容 */
static bool extract_json_string(const char *json, const char *key, char *out, size_t cap)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return false;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '"') return false;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 2 < cap) {
        if (*p == '\\' && p[1]) { out[o++] = *p++; out[o++] = *p++; }
        else out[o++] = *p++;
    }
    out[o] = 0;
    return true;
}

/* ------------------------------------------------------------------ */
/* UI                                                                  */
/* ------------------------------------------------------------------ */

static C3D_RenderTarget *g_top = NULL;
static C3D_RenderTarget *g_bot = NULL;
static C2D_TextBuf g_bufTop = NULL, g_bufBot = NULL;
static C2D_Text    g_txtTop, g_txtBot;
static bool        g_dirtyTop = true, g_dirtyBot = true;
static char        g_status[256];
static int         g_menu = -1;          /* -1 = 未打开 */
static const char *g_menuItems[] = {
    "1. API Key", "2. Base URL", "3. Model", "4. System prompt", "5. Back"
};

static void set_status(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_status, sizeof(g_status), fmt, ap);
    va_end(ap);
    g_dirtyBot = true;
}

static void rebuild_top(void)
{
    if (g_bufTop) C2D_TextBufDelete(g_bufTop);
    g_bufTop = C2D_TextBufNew(4096);

    static char tmp[VISIBLE_LINES * (LINE_BYTES + 4)];
    int idx[VISIBLE_LINES];
    int count = 0;

    int end = g_lineCount - 1 - g_scroll;
    if (end < 0) { end = g_lineCount - 1; g_scroll = 0; }
    for (int i = end; i >= 0 && count < VISIBLE_LINES; i--) idx[count++] = i;
    /* idx 现在是 新->旧，反转成 旧->新 */
    for (int i = 0; i < count / 2; i++) {
        int t = idx[i]; idx[i] = idx[count - 1 - i]; idx[count - 1 - i] = t;
    }

    float w = 0, h = 0;
    int first = 0;
    for (;;) {
        size_t n = 0;
        tmp[0] = 0;
        for (int j = first; j < count; j++) {
            n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s%s",
                                  g_lines[idx[j]], j == count - 1 ? "" : "\n");
            if (n >= sizeof(tmp) - 2) break;
        }
        C2D_TextParse(&g_txtTop, g_bufTop, tmp);
        C2D_TextGetDimensions(&g_txtTop, TEXT_SCALE, TEXT_SCALE, &w, &h);
        if (h <= 224.0f || first >= count - 1) break;
        first++;
        C2D_TextBufClear(g_bufTop);
    }
    g_dirtyTop = false;
}

static void rebuild_bot(void)
{
    if (g_bufBot) C2D_TextBufDelete(g_bufBot);
    g_bufBot = C2D_TextBufNew(1024);

    char tmp[1024];
    size_t n = 0;
    appendf(tmp, &n, sizeof(tmp), "3DS AI Chat   [%.16s]\n", cfg.model);
    appendf(tmp, &n, sizeof(tmp), "%s\n", g_status);
    if (g_menu >= 0) {
        appendf(tmp, &n, sizeof(tmp), "\n--- Settings ---\n");
        for (int i = 0; i < 5; i++)
            appendf(tmp, &n, sizeof(tmp), "%s %s\n", i == g_menu ? ">" : " ", g_menuItems[i]);
        appendf(tmp, &n, sizeof(tmp), "UP/DOWN select, A edit, B back\n");
    } else {
        appendf(tmp, &n, sizeof(tmp),
                "\nA Talk   X Settings\nY Clear   UP/DOWN Scroll\nSTART Exit\n");
    }
    if (!g_caAvailable)
        appendf(tmp, &n, sizeof(tmp), "! TLS verify OFF (no cacert.pem)\n");
    if (g_scroll > 0)
        appendf(tmp, &n, sizeof(tmp), "(scrolled up %d)\n", g_scroll);

    C2D_TextParse(&g_txtBot, g_bufBot, tmp);
    g_dirtyBot = false;
}

static void draw_frame(void)
{
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);

    C2D_TargetClear(g_top, COL_BG);
    C2D_SceneBegin(g_top);
    C2D_DrawText(&g_txtTop, C2D_WithColor, 8.0f, 8.0f, 0.0f,
                 TEXT_SCALE, TEXT_SCALE, COL_FG);

    C2D_TargetClear(g_bot, COL_BG_BOT);
    C2D_SceneBegin(g_bot);
    C2D_DrawText(&g_txtBot, C2D_WithColor, 8.0f, 8.0f, 0.0f,
                 0.5f, 0.5f, COL_DIM);

    C3D_FrameEnd(0);
}

static void ui_refresh(void)
{
    if (g_dirtyTop) rebuild_top();
    if (g_dirtyBot) rebuild_bot();
    draw_frame();
}

static void ui_touch(void)
{
    g_dirtyTop = true;
}

/* ------------------------------------------------------------------ */
/* 软件键盘输入                                                        */
/* ------------------------------------------------------------------ */

static bool ask_text(const char *hint, char *out, size_t cap, bool password)
{
    static SwkbdState swkbd;
    swkbdInit(&swkbd, SWKBD_TYPE_NORMAL, 2, -1);
    swkbdSetHintText(&swkbd, hint);
    swkbdSetValidation(&swkbd, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    swkbdSetInitialText(&swkbd, out);
    if (password) swkbdSetPasswordMode(&swkbd, SWKBD_PASSWORD_HIDE_DELAY);
    SwkbdButton btn = swkbdInputText(&swkbd, out, cap);
    g_dirtyTop = g_dirtyBot = true;
    return btn == SWKBD_BUTTON_RIGHT;
}

/* ------------------------------------------------------------------ */
/* 网络请求                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char   raw[RESP_CAP];
    size_t rawLen;
    char   sse[8192];
    size_t sseLen;
    bool   decided;
    bool   isSSE;
    char   ai[ACC_CAP];
    size_t aiLen;
    bool   gotAny;
} Resp;

static Resp *g_resp = NULL;

static bool build_body(char *body, size_t cap)
{
    char em[512], es[2048];
    json_escape(cfg.model, em, sizeof(em));
    json_escape(cfg.system, es, sizeof(es));

    size_t n = 0;
    body[0] = 0;
    appendf(body, &n, cap,
            "{\"model\":\"%s\",\"stream\":true,\"messages\":[{\"role\":\"system\",\"content\":\"%s\"}",
            em, es);
    for (int i = 0; i < g_histCount; i++) {
        char ec[MSG_BYTES * 2 + 16];
        json_escape(g_history[i].text, ec, sizeof(ec));
        appendf(body, &n, cap, ",{\"role\":\"%s\",\"content\":\"%s\"}",
                g_history[i].role, ec);
    }
    appendf(body, &n, cap, "]}");
    return n < cap - 1;
}

static void acc_append(Resp *r, const char *s)
{
    size_t len = strlen(s);
    if (r->aiLen + len + 1 >= ACC_CAP) return;
    memcpy(r->ai + r->aiLen, s, len + 1);
    r->aiLen += len;
}

static void handle_sse_line(char *line)
{
    size_t l = strlen(line);
    while (l && (line[l - 1] == '\r' || line[l - 1] == '\n')) line[--l] = 0;
    if (strncmp(line, "data:", 5) != 0) return;
    const char *p = line + 5;
    while (*p == ' ') p++;
    if (strncmp(p, "[DONE]", 6) == 0) return;

    static char raw[4096], text[4096];
    if (extract_json_string(p, "content", raw, sizeof(raw))) {
        json_unescape(raw, text, sizeof(text));
        if (*text) {
            line_append_utf8(text);
            acc_append(g_resp, text);
            g_resp->gotAny = true;
            ui_touch();
            ui_refresh();
        }
    } else if (extract_json_string(p, "message", raw, sizeof(raw))) {
        json_unescape(raw, text, sizeof(text));
        set_status("API: %s", text);
        line_append_utf8("\n[error] ");
        line_append_utf8(text);
        line_new();
        ui_touch();
        ui_refresh();
    }
}

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    Resp *r = (Resp *)userdata;
    size_t n = size * nmemb;
    if (n == 0) return 0;

    if (r->rawLen + n < sizeof(r->raw)) {
        memcpy(r->raw + r->rawLen, ptr, n);
        r->rawLen += n;
        r->raw[r->rawLen] = 0;
    }

    if (!r->decided) {
        r->decided = true;
        r->isSSE = (strncmp(ptr, "data:", 5) == 0 || strncmp(ptr, "event:", 6) == 0 || *ptr == ':');
        if (!r->isSSE) set_status("Non-stream response, waiting...");
    }

    if (r->isSSE) {
        for (size_t i = 0; i < n; i++) {
            char c = ptr[i];
            if (c == '\n') {
                r->sse[r->sseLen] = 0;
                handle_sse_line(r->sse);
                r->sseLen = 0;
            } else if (r->sseLen + 1 < sizeof(r->sse)) {
                r->sse[r->sseLen++] = c;
            }
        }
    }
    return n;
}

static void send_message(const char *text)
{
    if (!cfg.api_key[0]) { set_status("No API Key. Press X."); return; }

    hist_push("user", text);
    line_start("> ");
    line_append_utf8(text);
    line_new();
    line_start("AI: ");
    g_scroll = 0;
    set_status("Sending...");
    ui_touch();
    ui_refresh();

    static char body[BODY_CAP];
    if (!build_body(body, sizeof(body))) {
        set_status("Request too large. Press Y to clear.");
        return;
    }

    CURL *curl = curl_easy_init();
    if (!curl) { set_status("curl_easy_init failed"); return; }

    char auth[512];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", cfg.api_key);

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: text/event-stream");
    headers = curl_slist_append(headers, auth);

    static Resp resp;
    memset(&resp, 0, sizeof(resp));
    g_resp = &resp;

    curl_easy_setopt(curl, CURLOPT_URL, cfg.base_url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "3ds-ai-chat/1.0");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 90L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);

    if (g_caAvailable) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, CA_PATH);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    } else {
        /* 没有 CA 包时只能关闭校验，见 README 的安全提示 */
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }

    CURLcode res = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);

    if (res != CURLE_OK) {
        char raw[512], text[512];
        snprintf(raw, sizeof(raw), "curl error: %s", curl_easy_strerror(res));
        snprintf(text, sizeof(text), "%s", raw);
        set_status("%s", text);
        line_append_utf8("\n[error] ");
        line_append_utf8(text);
        line_new();
    } else if (!resp.isSSE) {
        /* 非流式回退：整段 JSON 直接取 choices[0].message.content */
        static char raw[ACC_CAP], text[ACC_CAP];
        if (extract_json_string(resp.raw, "content", raw, sizeof(raw))) {
            json_unescape(raw, text, sizeof(text));
            line_append_utf8(text);
            acc_append(&resp, text);
            resp.gotAny = true;
            set_status("Done (%ld)", httpCode);
        } else if (extract_json_string(resp.raw, "message", raw, sizeof(raw))) {
            json_unescape(raw, text, sizeof(text));
            set_status("HTTP %ld: %s", httpCode, text);
            line_append_utf8("\n[error] ");
            line_append_utf8(text);
        } else {
            set_status("HTTP %ld, no content", httpCode);
        }
        line_new();
    } else if (httpCode >= 400) {
        char raw[512], text[512];
        if (extract_json_string(resp.raw, "message", raw, sizeof(raw))) {
            json_unescape(raw, text, sizeof(text));
            set_status("HTTP %ld: %s", httpCode, text);
        } else {
            set_status("HTTP %ld", httpCode);
        }
        line_new();
    } else {
        if (resp.sseLen) { resp.sse[resp.sseLen] = 0; handle_sse_line(resp.sse); }
        set_status(resp.gotAny ? "Done" : "Empty reply");
        line_new();
    }

    if (resp.gotAny && resp.ai[0]) {
        hist_push("assistant", resp.ai);
    } else {
        /* 失败不把空的 assistant 消息塞进上下文 */
        if (g_histCount > 0 && !strcmp(g_history[g_histCount - 1].role, "user"))
            g_histCount--;   /* 移除本次 user，避免下次重复提问 */
    }

    g_resp = NULL;
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    ui_touch();
    ui_refresh();
}

/* ------------------------------------------------------------------ */
/* 设置菜单                                                            */
/* ------------------------------------------------------------------ */

static void menu_edit(int sel)
{
    char buf[1024];
    const char *hint = "";
    bool password = false;
    size_t cap = sizeof(buf);

    switch (sel) {
        case 0: snprintf(buf, sizeof(buf), "%s", cfg.api_key); hint = "Enter API Key"; password = true; cap = sizeof(cfg.api_key); break;
        case 1: snprintf(buf, sizeof(buf), "%s", cfg.base_url); hint = "Enter Base URL (full /chat/completions)"; cap = sizeof(cfg.base_url); break;
        case 2: snprintf(buf, sizeof(buf), "%s", cfg.model);   hint = "Enter Model"; cap = sizeof(cfg.model); break;
        case 3: snprintf(buf, sizeof(buf), "%s", cfg.system);  hint = "Enter System Prompt"; cap = sizeof(cfg.system); break;
        default: return;
    }
    if (!ask_text(hint, buf, cap, password))
        return;

    switch (sel) {
        case 0: snprintf(cfg.api_key,  sizeof(cfg.api_key),  "%.*s", (int)sizeof(cfg.api_key)  - 1, buf); break;
        case 1: snprintf(cfg.base_url, sizeof(cfg.base_url), "%.*s", (int)sizeof(cfg.base_url) - 1, buf); break;
        case 2: snprintf(cfg.model,    sizeof(cfg.model),    "%.*s", (int)sizeof(cfg.model)    - 1, buf); break;
        case 3: snprintf(cfg.system,   sizeof(cfg.system),   "%.*s", (int)sizeof(cfg.system)   - 1, buf); break;
    }
    if (cfg_save()) set_status("Saved to config.txt");
    else            set_status("WARNING: cannot write config.txt");
    g_dirtyBot = true;
}

/* ------------------------------------------------------------------ */
/* 主程序                                                              */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    (void)argc; (void)argv;

    gfxInitDefault();
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    C2D_Prepare();
    g_top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    g_bot = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);

    cfg_defaults();
    bool loaded = cfg_load();
    FILE *ca = fopen(CA_PATH, "rb");
    if (ca) { g_caAvailable = true; fclose(ca); }

    lines_clear();
    line_append_utf8("3DS AI Chat  /  OpenAI-compatible API");
    line_new();
    line_append_utf8("A: talk   X: settings   START: exit");
    line_new();
    line_new();

    /* 网络初始化：SOC 需要对齐的 1MB 缓冲 */
    static u32 *socBuffer = NULL;
    socBuffer = (u32 *)memalign(SOC_ALIGN, SOC_BUFFERSIZE);
    Result socRes = socBuffer ? socInit(socBuffer, SOC_BUFFERSIZE) : -1;
    if (R_FAILED(socRes)) {
        set_status("socInit FAILED: 0x%08lX", (unsigned long)socRes);
    } else {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        set_status(loaded ? "Ready. Press A to chat." : "First run: press X to set API Key.");
    }
    if (!g_caAvailable) {
        /* 状态栏会显示 TLS verify OFF 警告 */
    }
    if (!loaded) {
        char key[256] = "";
        if (ask_text("Enter API Key (saved to SD)", key, sizeof(key), true)) {
            snprintf(cfg.api_key, sizeof(cfg.api_key), "%s", key);
            if (cfg_save()) set_status("API Key saved. Press A to chat.");
            else            set_status("WARNING: cannot write config.txt");
        } else {
            set_status("Press X later to set API Key.");
        }
    }

    ui_touch();
    g_dirtyBot = true;
    ui_refresh();

    while (aptMainLoop()) {
        hidScanInput();
        u32 k = hidKeysDown();

        if (k & KEY_START) break;

        if (g_menu >= 0) {
            if (k & KEY_DUP)   { g_menu = (g_menu + 4) % 5; g_dirtyBot = true; }
            if (k & KEY_DDOWN) { g_menu = (g_menu + 1) % 5; g_dirtyBot = true; }
            if (k & KEY_B)     { g_menu = -1; g_dirtyBot = true; }
            if (k & KEY_A) {
                if (g_menu == 4) g_menu = -1;
                else menu_edit(g_menu);
                g_dirtyBot = true;
            }
        } else {
            if (k & KEY_A) {
                char msg[MSG_BYTES] = "";
                if (ask_text("Say something (Chinese pinyin / English OK)", msg, sizeof(msg), false))
                    send_message(msg);
            }
            if (k & KEY_X) { g_menu = 0; g_dirtyBot = true; }
            if (k & KEY_Y) {
                hist_clear();
                lines_clear();
                line_append_utf8("New conversation.");
                line_new();
                set_status("Conversation cleared.");
                ui_touch();
            }
            if (k & KEY_DUP && g_scroll < g_lineCount - 1) { g_scroll++; ui_touch(); }
            if (k & KEY_DDOWN && g_scroll > 0)             { g_scroll--; ui_touch(); }
        }

        ui_refresh();
    }

    curl_global_cleanup();
    if (socBuffer) { socExit(); free(socBuffer); }
    if (g_bufTop) C2D_TextBufDelete(g_bufTop);
    if (g_bufBot) C2D_TextBufDelete(g_bufBot);
    C2D_Fini();
    C3D_Fini();
    gfxExit();
    return 0;
}
