#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <signal.h>
#if defined(__linux__) || defined(__unix__)
#include <execinfo.h>   // 崩溃时打栈（见 crash_handler）：偶发段错误没有栈就只能靠猜
#define TEST_HAVE_BACKTRACE 1
#else
#define TEST_HAVE_BACKTRACE 0   // mingw 没有 execinfo.h ⇒ 那一边不打栈（其余逻辑照旧 ✓）
#endif
#include "utils.h"
#include "ffrdp.h"
#include "ffcrypto.h"   // 应用侧加密模块（可选：不给 --key 就完全走明文）

#define TEST_VERSION            "1.1.0" // 与 build.sh 生成的 libffrdp.pc 里的 Version 保持一致
#define TEST_DUMP_INTERVAL_MS   10000   // 每隔这么久打印一次诊断
#define TEST_PEER_SILENCE_MS    2000    // 这么久没收到对端数据就认为它失联（见 peer_is_lost）
// "还没连上"时用另一把尺子（见 peer_is_lost_preconnect）：2 s 比协议的握手重传节奏还短 ——
// 15 客户端同时建连时总有几条 SYN 撞在接收缓冲/调度上，应用层 2 s 一到就重建上下文，
// 协议那条连接还没来得及重传（1018-205625：4 条 `never connected; app-level silence` ⇒ client6/15
// 各多出 1/3 个上下文，summary 被切成两段）。5 s ≈ 与 keepalive 同一量级 ✓。
#define TEST_PEER_CONNECT_MS    5000
#define TEST_SPEED_INTERVAL_MS  1000    // 发送限速：每这么久补一次令牌（见 peer_thread）
#define TEST_STREAM_MAX        (256 * 1024) // 接收侧累积缓冲：ffrdp_recv 是字节流，消息要自己拼回来
#define TEST_RECV_WAIT_MS       10      // 没有数据时 ffrdp_recv 等这么久：应用侧的节拍点

// 每条消息（全小端）：[4B len][4B seq][payload][4B crc32]；len 含头尾，crc 覆盖 len+seq+payload。
// ffrdp_recv 是有序字节流（没有消息边界）⇒ 必须自带定长头；ffrdp_send 是原子的 ⇒ 只有 ret == len 时才 seq+1。
#define TEST_MSG_OVERHEAD       12

// ── A1：真机逐消息延迟量具（notes §26.93）────────────────────────────────────
// 为什么要它 ✗：这一层原来只有"字节数 / 重传率"，而延迟相关的判据（pacing / 截止时间 / 重传等待）
// 全是**分位数** ⇒ 以前只能靠吞吐侧面猜 ✓（仿真那一半已在 notes §26.92 落地 ✓）。
//
// 为什么做成开关 ✗✓：它改的是**消息格式**（尾部多 4 字节发送时刻），而 v1 互通矩阵用的是 dist 里
// 另一份旧格式的 `test_ffrdp_v11_*` ⇒ 默认关 = 与改造前**逐字节相同** ✓；两端都要 `TEST_STAMP=1` ✓。
//
// 时间戳放在 **crc 之后**（`[len][seq][payload][crc][stamp]`）⇒ crc 的覆盖范围与改造前逐字相同
// ⇒ "每次重发前刷新时间戳"不必重算 crc ✓（16 KB 的 crc 在 60 MB/s 下不是免费的 ✗）。
// 分桶用 **100 µs** 一档（不是 1 ms ✗）：lo 上 p50 落在 0~1 ms，毫秒档会把整条分布压成一个 0 ✓
// ⇒ 覆盖 0..1024 ms 共 10240 档（约 40 KB/连接，只在栈上、随线程退出即消失 ✓）。
#define TEST_LAT_UNIT_US 100
#define TEST_LAT_MAX_MS  1024
#define TEST_LAT_BUCKETS ((TEST_LAT_MAX_MS) * (1000 / TEST_LAT_UNIT_US))

static int g_stamp = -1;                 // -1 = 还没读环境变量
static int stamp_on(void)
{
    if (g_stamp < 0) { const char *e = getenv("TEST_STAMP"); g_stamp = (e && *e) ? (atoi(e) != 0) : 0; }
    return g_stamp;
}
static int msg_oh(void) { return TEST_MSG_OVERHEAD + (stamp_on() ? 4 : 0); }   // 一条消息的固定开销

// 退出只有一条路：输入 quit/exit（或 stdin 结束）⇒ 收尾 + verify 汇总 + ffrdp_free；Ctrl+C 直接结束、看不到汇总（接受的代价）。
static volatile int g_exit = 0;
static char server_bind_ip[32] = "0.0.0.0";
static char client_cnnt_ip[32] = "127.0.0.1";
static int  server_bind_port   = 8000;
static int  client_cnnt_port   = 8000;
// --server=/--client= 的值里含 "://" 时，整串当成**完整 URL** 原样交给 ffrdp_init：
//   --server="ffrdponffp2p://ffp2p.nat100.top,local:uuid_a"
//   --client="ffrdponffp2p://uuid_a@ffp2p.nat100.top,local:uuid_b"
// p2p 下没有 ip:port 可拆，所以这两条走独立缓冲（ip/port 保持默认，只用于打印）。
static char server_url[512] = "";
static char client_url[512] = "";
// --dtoken=<token>：p2p 的设备凭证，**不进 URL** —— init 之后用 ffrdp_set(ctx,"dtoken",tok)
// 下发，再 set("i_state","1") 起链（init 只创建、不建链）。单端进程（--server 或 --client
// 只给一条）用它最直接；同机双端自测时两端会共用这一个 token，请改用 URL 里的逗号键
// （...,dtoken:<各自 token>），库按同名键"最后一个为准"，URL 里的照样生效。
static char g_dtoken[128] = "";
// 任一 URL 带 "://" ⇒ p2p 模式：建链要等打洞（秒级到几十秒），"还没连上"的宽限期不能再用 5 s
static int  g_p2p_mode = 0;

// URL 的 scheme **写死了协议层角色**（ffrdp_init 只看 scheme 决定谁发 SYN、谁等 SYN），而
// --server=/--client= 决定的是**应用层**角色（谁去 accept、谁在主连接上收发）。
// 两者不一致时，同一侧会"协议层当客户端、应用层当服务端"（或反过来），现象是：
// 链路就绪、p2p 也稳，但握手/数据永远不动，日志里连一条 [peer] status 都看不到。
// ⇒ 启动时就拒绝，别让它跑到线上去猜。
// 返回 0 = 一致（或没给 URL）；-1 = 不认识 scheme / 角色相反（原因已打印）。
static int url_check_role(const char *url, int want_server)
{
    int srv;

    if (!url || !url[0]) return 0;  // 没给 URL（ip:port 或该角色未启用）⇒ 无需校验
    if (strncmp(url, "ffrdponffp2p://", 15) == 0) {
        // p2p 的角色在 URL 里：authority 里 @ 前是对端 uuid ⇒ 客户端；没有 @ ⇒ 服务端。
        // @ 只有落在 authority（第一个 ',' 之前）才算。
        const char *auth = url + 15;
        const char *end  = strchr(auth, ',');
        const char *at   = strchr(auth, '@');
        srv = (at && (!end || at < end)) ? 0 : 1;
    }
    else if (strncmp(url, "ffrdps://",         9) == 0) srv = 1;
    else if (strncmp(url, "ffrdpc://",         9) == 0) srv = 0;
    else {
        printf("✗ %s\n  scheme 不认识：只认 ffrdps:// ffrdpc:// ffrdponffp2p://\n", url);
        return -1;
    }
    if (srv != (want_server ? 1 : 0)) {
        printf("✗ %s\n  scheme 是%s端，但这里是 --%s= —— 两端角色必须一致\n",
               url, srv ? "服务" : "客户", want_server ? "server" : "client");
        printf("  scheme 决定协议层角色（谁发 SYN、谁等 SYN），开关决定应用层角色；\n"
               "  不一致时本侧会同时按两个角色跑，握手永远走不完（现象：链路就绪但一条 status 都没有）。\n");
        printf("  正解：--%s=%s\n", want_server ? "server" : "client",
               want_server ? "ffrdponffp2p://<signal>,local:<uuid>"
                           : "ffrdponffp2p://<uuid_srv>@<signal>,local:<uuid>");
        return -1;
    }
    return 0;
}

// p2p 实例：init 只创建、不建链 ⇒ 凭证与起链都走 ffrdp_set（URL 里不写 dtoken）。
// 返回 0 = 已起链 / 这个 URL 不是 p2p（不归它管）；-1 = set 失败（已打印）。
static int p2p_start_by_set(void *ffrdp, const char *url, const char *name)
{
    if (!url || strncmp(url, "ffrdponffp2p://", 15) != 0) return 0;
    if (g_dtoken[0] && ffrdp_set(ffrdp, "dtoken", g_dtoken) != 0) {
        printf("<2> %s: ffrdp_set(dtoken) 失败\n", name);
        return -1;
    }
    if (ffrdp_set(ffrdp, "i_state", "1") != 0) {
        printf("<2> %s: ffrdp_set(i_state=1) 起链失败\n", name);
        return -1;
    }
    return 0;
}

// ①-41 的两个应用侧旋钮（env ✓，默认 = 老行为 ✓）：
//   TEST_APP_SENDRETRY：send 被拒后立刻重试几次（0 = 下一个循环再说，会白等一次 10ms 的 recv ✗）；
//   TEST_APP_SENDWAIT_MS：送进 ffrdp_send 的等待额 —— 队列删掉之后，反压改由协议在 cond 上做 ✓。
static int  app_sendwait_get(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("TEST_APP_SENDWAIT_MS"); v = (e && *e) ? atoi(e) : 0; }
    return v;   // 0 = 老行为（立即被拒）；>0 = 最多等这么久；<0 = 等到能放 ✓
}

static int  app_sendretry_get(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("TEST_APP_SENDRETRY"); v = (e && *e) ? atoi(e) : 0; }
    return v;
}

// 应用层"多久没收到字节就判对端失联"（只对**还没连上**的连接生效，见 peer_is_lost_preconnect）：
// 默认 TEST_PEER_CONNECT_MS。⚠️ 别改回 2 s：15 客户端同时建连时 SYN 丢一次就够触发重建了；
// 高 RTT 链路上这条更不该紧（协议侧 keepalive 本来就是 max(idle, 4×RTT) ✓）。

static int  server_max_send_size = 16 * 1024;
static int  client_max_send_size = 16 * 1024;
static int  send_speed           = 0;   // 本进程的发送限速，单位 KB/s（1024 B）；0 = 不限速
// 单向档（评测用），两端各取一个；不设 ⇒ 双向对称，行为与以前逐字相同 ✓
//   --send_only  本端只发：**不期待入向应用数据**（连通用 ffrdp_isdead 判，而不是"收到首字节"）
//   --recv_only  本端只收：**一个应用字节都不生成**
// ⚠ 不能用 --send_speed=0 当"不发"：quota=0 只是关掉令牌桶 ⇒ 全速发 ✗（见 link_loop 的 quota）
static int  g_send_only          = 0;
static int  g_recv_only          = 0;
// 诊断打印间隔可配（默认 10 s ⇒ 与以前逐字相同）。60 s 的短轮次里要 12 个采样点就得 5 s ✓
static int  g_dump_ms            = TEST_DUMP_INTERVAL_MS;
// dump 的节拍必须**全局**（见 link_loop 尾部）：服务端每条连接一个线程，各自计时的话
// 同一次 dump 会被打 15 遍（实测 120 s/10 s 的日志里有 181 个块），时间序列就没法对齐 ✗。
static uint32_t g_dump_tick      = 0;
static int  g_idle_sec           = 0;   // FFRDP_IDLE>0：**不发应用数据**，专门验 keepalive 不误杀 ✓
static int  g_do_close           = 0;   // FFRDP_CLOSE=1：退出前用 ffrdp_close() 主动关（验四次挥手）✓
static int  g_use_hs             = 1;   // 本侧是否走握手（FFRDP_HS=0 ⇒ 老路径 ⇒ 服务端句柄就是 0 ✓）
// ①-22：应用侧突发开关（env TEST_APP_BURST>0 才打开 ✓，默认 0 ⇒ 一个字节的行为都不动 ✓）——
// 用来把"应用节拍"与"协议容量"分开（v1.1 每圈搬 ≈65 KB、v2 ≈8.2 KB ⇒ 混在一起指不出等在哪 ✗）。
static int  g_app_burst          = 0;
// ①-32b：应用侧等待点做成旋钮（env TEST_APP_RECVWAIT_MS / TEST_APP_SPIN_US ✓）。默认 10/0 ⇒ 与现状逐字一致 ✓
//（RECVWAIT=0 ⇒ 非阻塞 ✓；没有数据时 SPIN_US 短睡，免得空转吃满 CPU ✗）。
static int  g_recv_wait_ms       = TEST_RECV_WAIT_MS;
static int  g_spin_us            = 0;
static pthread_mutex_t g_mutex;

// ①-23：应用侧的 µs 时钟（只读 ✓）；ms 口径看不出"带超时的 recv"那一段的节奏 ✓。
static uint32_t app_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull);
}

// 一个"对等端"的运行参数。两侧跑的是同一个循环，差别只在下面这几项。
typedef struct {
    const char *name;      // 本端名字（打印用）
    const char *peer;      // 对端名字（打印用）
    const char *msg_up;    // 第一次收到对端数据时打印的那句
    int         is_server; // 传给 ffrdp_init：1 = 服务端，0 = 客户端
    char       *ip;        // 绑定 / 连接地址
    int        *port;      // 端口（指向命令行解析出来的全局变量）
    int        *send_size; // 本端每条消息的最大字节数（含 framing 头尾）
    int        *send_speed;// 发送限速 KB/s（0 = 不限速），指向命令行解析出来的全局变量
    const char *url;       // 完整 URL（*onffp2p:// 等）；非空时忽略 ip/port，原样交给 ffrdp_init
} TEST_PEER;

static TEST_PEER g_peers[] = {
    { "server", "client", "client connected !"    , 1, server_bind_ip, &server_bind_port,
      &server_max_send_size, &send_speed, server_url },
    { "client", "server", "connect to server ok !", 0, client_cnnt_ip, &client_cnnt_port,
      &client_max_send_size, &send_speed, client_url },
};
#define TEST_PEER_SERVER  (&g_peers[0])
#define TEST_PEER_CLIENT  (&g_peers[1])

// ---------------------------------------------------------------- 校验相关的工具

static uint32_t g_crc_table[256];
// slice-by-8 的另 7 张表：一次吃 8 字节（原来 1 字节查一次表 ✓ 实测占整进程 CPU 的 ~29% ✗）
static uint32_t g_crc_t8[8][256];

// 应用句柄队列：事件回调是在**协议锁里**被调用的 ⇒ 这里只入队 ✓（绝不回调 ffrdp_* ✗ 会自锁 ✓）；
// 服务端另起 link 线程取走句柄 ⇒ 一个服务端能同时服务 N 个客户端 ✓。
// ⚠️ 下面写死的 64 必须与 ffrdp.c 的 FFRDP_MAXCONN 一致 —— 那个宏不在头文件里（test.c 是独立编译单元 ✓）。
#define TEST_MAX_LINK   16     // = ffrdp.c 的 FFRDP_MAXCONN
static pthread_mutex_t g_accept_lock = PTHREAD_MUTEX_INITIALIZER;
static int  g_accept_q[TEST_MAX_LINK];
static int  g_accept_qn;

static int accept_pop(void)
{
    int h = -1;
    pthread_mutex_lock(&g_accept_lock);
    if (g_accept_qn > 0) {
        h = g_accept_q[0];
        memmove(g_accept_q, g_accept_q + 1, (size_t)(--g_accept_qn) * sizeof(g_accept_q[0]));
    }
    pthread_mutex_unlock(&g_accept_lock);
    return h;
}

// ── 加密（可选：--key=<64 hex> / FFRDP_KEY）────────────────────────────────────
// 一个 ffrdp 上下文一个实例。**同一进程可以既有 server 又有 client**（本程序就支持），
// 两者的角色相反、方向密钥映射也相反 ⇒ 实例随 cbctx 传进回调，绝不能用全局的一份。
//
// 盐（每连接每方向 8 字节，明文）怎么走：发送方 ffc_set_salt(TX) 后把 8 字节作为该方向的
// **第一批数据**发出去（模块原样放过、不解密）；接收方什么都不用做 —— 模块在第一次
// ffc_crypt(RX) 时自己把这 8 字节读成盐，应用只需在读流时丢掉这 8 字节（rx_skip）。
// 多客户端（1 camera + N monitor）必须这么做，否则 N 条连接共用同一段密钥流（two-time pad）。
//
// ⚠️ 下面所有数组的下标都是**密码槽**（0..TEST_MAX_LINK-1），**不是**连接句柄。
//    句柄 = 代号 × FFRDP_MAXCONN + 槽号，槽位复用时代号 +1 ⇒ 句柄会变成 17、33…
//    直接拿句柄当下标会越界（ffc_crypt 对越界是**静默不加密** ⇒ 线上明文、对端解出乱码，
//    而且没有任何报错）。句柄 → 槽的映射见 crypto_slot_get()。
typedef struct {
    FFC_CTX *fc;                           // NULL = 不加密（线上明文，行为与改造前逐字相同）
    pthread_mutex_t lock;                  // 保护下面两张表：回调和 link 线程都会碰
    uint8_t  used        [TEST_MAX_LINK];  // 1 = 该槽在用
    int      hnd         [TEST_MAX_LINK];  // 该槽当前对应的句柄（-1 = 空）
    uint8_t  rx_need_salt[TEST_MAX_LINK];  // 1 = 还没通知读流侧"要丢 8 字节盐"
    uint8_t  rx_skip     [TEST_MAX_LINK];  // 读流时要丢弃的字节数（= 盐长度）
} TEST_CRYPTO;

static uint8_t g_key[FFC_KEY_LEN];
static int     g_key_set = 0;

// 盐只要求**唯一**，不要求不可预测（它是 nonce，不是密钥）：时间 + pid + 地址混一下即可。
static void salt_make(uint8_t out[FFC_SALT_LEN])
{
    static uint32_t s;
    if (!s) s = get_timestamp32_ms() ^ ((uint32_t)getpid() << 16) ^ (uint32_t)(uintptr_t)&s;
    for (int i = 0; i < (int)FFC_SALT_LEN; i++) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        out[i] = (uint8_t)(s >> 8);
    }
}

static void crypto_init(TEST_CRYPTO *cr, int is_server)
{
    memset(cr, 0, sizeof(*cr));
    pthread_mutex_init(&cr->lock, NULL);
    for (int i = 0; i < TEST_MAX_LINK; i++) { cr->hnd[i] = -1; cr->rx_need_salt[i] = 1; }
    if (g_key_set) {
        cr->fc = ffc_new(g_key, is_server);
        if (!cr->fc) printf("✗ ffc_new failed -- falling back to plaintext\n");
    }
}

// 排查用（TEST_CRYPTO_DBG=1）：把"句柄 → 槽 / 盐 / 丢字节"打到 stderr。
// 加密接错时的表现只有"crc/len 错"，没有这张轨迹就只能猜是哪一端、哪条连接先错位的。
static int cdbg_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("TEST_CRYPTO_DBG") ? 1 : 0;
    return on;
}
#define CDBG(...) do { if (cdbg_on()) { fprintf(stderr, __VA_ARGS__); fflush(stderr); } } while (0)

// ── 句柄 → 密码槽 ─────────────────────────────────────────────────────────────
// 为什么需要这张表：句柄 = 代号 × FFRDP_MAXCONN + 槽号，**同一个槽被复用时代号 +1**
// （ffrdp.h 的"槽位回收、句柄不复活"）⇒ 重连后句柄是 17、33…，拿它当数组下标必然越界。
// 加锁的原因：DECRYPT / ACCEPT / DISCONN 在协议线程（持 ffrdp->lock），收发在 link 线程。
// 锁序：回调里是 ffrdp->lock → cr->lock；link 线程只短暂拿 cr->lock，且**不在**锁内调 ffrdp_*
//       ⇒ 不存在反向拿锁，不会死锁。
static int crypto_slot_get(TEST_CRYPTO *cr, int handle)   // 查；没有就分配。-1 = 不加密 / 槽满
{
    int i, s = -1;
    if (!cr || !cr->fc || handle < 0) return -1;

    pthread_mutex_lock(&cr->lock);
    for (i = 0; i < TEST_MAX_LINK; i++) if (cr->used[i] && cr->hnd[i] == handle) { s = i; break; }
    if (s < 0) {
        for (i = 0; i < TEST_MAX_LINK; i++) if (!cr->used[i]) { s = i; break; }
        if (s >= 0) {
            cr->used[s] = 1; cr->hnd[s] = handle;
            cr->rx_need_salt[s] = 1; cr->rx_skip[s] = 0;
            ffc_drop(cr->fc, s);       // 这个槽可能被上一条连接用过 ⇒ 清掉它的密钥流
            CDBG("[crypto] alloc handle=%d -> slot=%d\n", handle, s);
        } else {
            static int warned;
            if (!warned) { warned = 1; printf("✗ crypto slots exhausted (%d) -- further connections run in PLAINTEXT\n", TEST_MAX_LINK); }
        }
    }
    pthread_mutex_unlock(&cr->lock);
    return s;
}

static void crypto_slot_drop(TEST_CRYPTO *cr, int handle)  // 连接断开：清密钥流 + 还槽
{
    int i, s = -1;
    if (!cr || !cr->fc || handle < 0) return;

    pthread_mutex_lock(&cr->lock);
    for (i = 0; i < TEST_MAX_LINK; i++) if (cr->used[i] && cr->hnd[i] == handle) { s = i; break; }
    if (s >= 0) {
        ffc_drop(cr->fc, s);
        cr->used[s] = 0; cr->hnd[s] = -1;
        cr->rx_need_salt[s] = 1; cr->rx_skip[s] = 0;
        CDBG("[crypto] free  handle=%d slot=%d\n", handle, s);
    }
    pthread_mutex_unlock(&cr->lock);
}

static void crypto_rx_first(TEST_CRYPTO *cr, int s)   // 该方向第一帧：通知读流侧丢 8 字节盐
{
    if (!cr || s < 0) return;
    pthread_mutex_lock(&cr->lock);
    if (cr->rx_need_salt[s]) {
        cr->rx_need_salt[s] = 0; cr->rx_skip[s] = FFC_SALT_LEN;
        CDBG("[crypto] rx-first slot=%d -> skip %d\n", s, (int)FFC_SALT_LEN);
    }
    pthread_mutex_unlock(&cr->lock);
}

static int crypto_rx_skip(TEST_CRYPTO *cr, int s, int n)   // 取"这次要丢几字节"并扣减
{
    int d = 0;
    if (!cr || s < 0 || n <= 0) return 0;
    pthread_mutex_lock(&cr->lock);
    if (cr->rx_skip[s] > 0) {
        d = cr->rx_skip[s] < n ? (int)cr->rx_skip[s] : n;
        cr->rx_skip[s] = (uint8_t)(cr->rx_skip[s] - d);
    }
    pthread_mutex_unlock(&cr->lock);
    return d;
}

// "--key=<64 个十六进制字符>" / FFRDP_KEY：不设 ⇒ 不加密。返回 0 = 解析成功
static int key_parse_hex(const char *hex, uint8_t out[FFC_KEY_LEN])
{
    int n = 0;
    if (!hex) return -1;
    while (*hex == ' ' || *hex == '\t') hex++;
    if (hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) hex += 2;
    while (*hex && n < FFC_KEY_LEN) {
        int hi, lo, a, b;
        if (*hex == ':' || *hex == '-' || *hex == ' ') { hex++; continue; }
        a = *hex; b = hex[1];
        hi = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : (a >= 'A' && a <= 'F') ? a - 'A' + 10 : -1;
        lo = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : (b >= 'A' && b <= 'F') ? b - 'A' + 10 : -1;
        if (hi < 0 || lo < 0) return -1;
        out[n++] = (uint8_t)((hi << 4) | lo);
        hex += 2;
    }
    while (*hex == ' ' || *hex == '\t') hex++;
    return (n == FFC_KEY_LEN && *hex == 0) ? 0 : -1;
}

// ── 断开原因（FFRDP_DISCONN 的 ev->code）──────────────────────────────────────
// 为什么必须在这里记 ✗：对端发 FIN 干净关闭之后，协议**当场回收句柄** ⇒ link 线程随后调
// `ffrdp_isdead(handle)` 走的是"句柄无效 = 已断"那条路，返回 1 —— 与 keepalive 超时判死**完全同形**，
// 于是日志里全打成 `lost ! ... protocol says dead`（1018-191359 收尾那 15 行就是），紧挨着的
// `[hs] FIN rx (server)` 才是真实原因 ⇒ 看日志的人只能猜 ✗。
// DISCONN 事件在两个场合都会到（协议线程，持锁）⇒ 这里只入一张小环表（不回调 ffrdp_* ✗ 会自锁）。
#define TEST_DISC_SLOTS  (TEST_MAX_LINK * 2)
static pthread_mutex_t g_disc_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { int handle, code; } g_disc[TEST_DISC_SLOTS];
static int g_disc_n;

static void disc_note(int handle, int code)
{
    int k;
    pthread_mutex_lock(&g_disc_lock);
    k = g_disc_n % TEST_DISC_SLOTS;
    g_disc[k].handle = handle; g_disc[k].code = code; g_disc_n++;
    pthread_mutex_unlock(&g_disc_lock);
}

// 取该句柄**最新一次**断开原因；0 = 没记到（老协议/别的原因）。
static int disc_reason(int handle)
{
    int i, r = 0;
    pthread_mutex_lock(&g_disc_lock);
    for (i = 0; i < TEST_DISC_SLOTS && i < g_disc_n; i++) {
        int k = (g_disc_n - 1 - i + TEST_DISC_SLOTS) % TEST_DISC_SLOTS;
        if (g_disc[k].handle == handle) { r = g_disc[k].code; break; }
    }
    pthread_mutex_unlock(&g_disc_lock);
    return r;
}

static const char *disc_name(int code)
{
    switch (code) {
    case FFRDP_DISCONN_PEER_FIN:   return "peer FIN (clean close)";
    case FFRDP_DISCONN_TIMEOUT:    return "keepalive timeout (peer silent)";
    case FFRDP_DISCONN_HS_TIMEOUT: return "handshake timeout";
    case FFRDP_DISCONN_LOCAL:      return "local teardown (ffrdp_close)";
    default:                       return "unknown";
    }
}

static long on_event(void *cbctx, const FFRDP_EVENT *ev)
{
    TEST_CRYPTO *cr = (TEST_CRYPTO*)cbctx;
    // 加密/解密（原地改、等长）——回调在协议锁里跑 ⇒ 只做变换，绝不回调 ffrdp_* ✓
    if (ev->type == FFRDP_ENCRYPT) {
        if (!cr || !cr->fc) return FFRDP_NOT_CONSUMED;
        int s = crypto_slot_get(cr, ev->conn);   // 句柄 → 密码槽（和 DECRYPT 同一张表）
        if (s >= 0) ffc_crypt(cr->fc, s, FFC_TX, ev->buf, ev->len);
        return FFRDP_NOT_CONSUMED;
    }
    if (ev->type == FFRDP_DECRYPT) {
        if (!cr || !cr->fc) return FFRDP_NOT_CONSUMED;
        // 句柄 → 密码槽（**不能**拿句柄当下标：槽位复用后句柄会变成 17、33…）
        int s = crypto_slot_get(cr, ev->conn);
        if (s >= 0) {
            // 该方向最前面的 8 字节明文盐是**模块自己**从流里读的（原样放过、不解密），这里只管
            // 通知读流侧把这 8 字节丢掉。绝不能再 ffc_set_salt(RX)：那会多跳 8 字节 ⇒ 全乱。
            crypto_rx_first(cr, s);
            ffc_crypt(cr->fc, s, FFC_RX, ev->buf, ev->len);
        }
        return FFRDP_NOT_CONSUMED;
    }
    if (ev->type == FFRDP_ACCEPT) {
        pthread_mutex_lock(&g_accept_lock);
        if (g_accept_qn < TEST_MAX_LINK) g_accept_q[g_accept_qn++] = ev->conn;
        else {   // ✗ 队列满 ⇒ 这个句柄没人取、也不会有人 close ⇒ 那条连接变成"没人读"的僵尸：
                 // 它的接收缓冲会一直满、每条 ack 都把窗口报成 0（1018-162334 那批 0.00 MB/s 的根子之一 ✗）。
                 // 回调是在协议锁里被调用的 ⇒ 这里**不能**调 ffrdp_close（会自锁），只能让它看得见 ✓。
            printf("accept queue full (%d), handle %d dropped -- this connection will hang the peer\n",
                   g_accept_qn, ev->conn);
            fflush(stdout);
        }
        pthread_mutex_unlock(&g_accept_lock);
        printf("accept ok: handle %d\n", ev->conn); fflush(stdout);
    } else if (ev->type == FFRDP_DISCONN) {
        // 加密状态跟着连接走：不清的话，重连后会带着上一个连接的密钥流偏移继续跑
        // ⇒ 从第一条数据起就是乱码（而且没有任何报错）。
        // 这里同时把密码槽还掉（句柄随连接一起失效 ⇒ 新连接会拿到新的槽/新的句柄）。
        crypto_slot_drop(cr, ev->conn);
        disc_note(ev->conn, ev->code);   // 普通跑法只记账、不打印（日志量与以前一致 ✓）
        if (g_do_close || g_idle_sec) {  // 两个验收模式下才打印
            printf("DISCONN: handle %d -- %s (code %d)\n", ev->conn, disc_name(ev->code), ev->code);
            fflush(stdout);
        }
    }
    return FFRDP_NOT_CONSUMED;
}

static void crc32_init(void) // CRC-32 (IEEE 802.3)，查表，只在 main 里调用一次
{
    uint32_t i, j, c;
    for (i = 0; i < 256; i++) {
        for (c = i, j = 0; j < 8; j++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        g_crc_table[i] = c;
    }
    for (i = 0; i < 256; i++) g_crc_t8[0][i] = g_crc_table[i];
    for (j = 1; j < 8; j++) {
        for (i = 0; i < 256; i++) {
            uint32_t v = g_crc_t8[j - 1][i];
            g_crc_t8[j][i] = (v >> 8) ^ g_crc_table[v & 0xFF];
        }
    }
}

// 小端 32 位读，与 put32/get32 同口径：-O2 在 LE 机器上就是一条 32 位读 ✓（BE 上也不会读错 ✓）
static uint32_t crc_ld32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// slice-by-8：8 字节一拍（前 4 字节与余数异或、后 4 字节直接查表 ✓）。与逐字节版逐位等价，
// 用 /tmp/crc-check 对过标准向量 0xCBF43926 与 0..16384 全长度随机数据 ✓。
static uint32_t crc32(const uint8_t *buf, int len)
{
    uint32_t c = 0xFFFFFFFFu;
    const uint8_t *p = buf;
    while (len >= 8) {
        uint32_t a = crc_ld32(p) ^ c;
        uint32_t b = crc_ld32(p + 4);
        c = g_crc_t8[7][ a        & 0xFF] ^ g_crc_t8[6][(a >>  8) & 0xFF] ^
            g_crc_t8[5][(a >> 16) & 0xFF] ^ g_crc_t8[4][(a >> 24) & 0xFF] ^
            g_crc_t8[3][ b        & 0xFF] ^ g_crc_t8[2][(b >>  8) & 0xFF] ^
            g_crc_t8[1][(b >> 16) & 0xFF] ^ g_crc_t8[0][(b >> 24) & 0xFF];
        p += 8; len -= 8;
    }
    while (len-- > 0) c = g_crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static uint32_t xs32(uint32_t *s) // 小而快的伪随机（rand() 在回环速率下会成为瓶颈）
{
    *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5;
    return *s;
}

static void put32(uint8_t *p, uint32_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static uint32_t get32(const uint8_t *p)   { return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24); }

// 生成 seq 号消息到 buf，返回整条长度（≤ buf_max）；失败返回 -1
static int msg_build(uint8_t *buf, int buf_max, uint32_t seq, int max_payload, uint32_t *rnd)
{
    int paylen, total, i, oh = msg_oh();
    if (buf_max <= oh || max_payload < 1) return -1;
    if (max_payload > buf_max - oh) max_payload = buf_max - oh;
    paylen = 1 + (int)(xs32(rnd) % (uint32_t)max_payload);
    total  = oh + paylen;
    put32(buf + 0, (uint32_t)total);
    put32(buf + 4, seq);
    for (i = 0; i < paylen; i += 4) {
        uint32_t r = xs32(rnd); int left = paylen - i;
        if (left >= 4) { buf[8+i]=(uint8_t)r; buf[9+i]=(uint8_t)(r>>8); buf[10+i]=(uint8_t)(r>>16); buf[11+i]=(uint8_t)(r>>24); }
        else memcpy(buf + 8 + i, &r, (size_t)left);
    }
    put32(buf + 8 + paylen, crc32(buf, 8 + paylen));   // crc 覆盖 len+seq+payload（与改造前逐字相同 ✓）
    if (stamp_on()) put32(buf + 8 + paylen + 4, app_us());   // 占位；真正发送前由 msg_stamp() 刷新 ✓
    return total;
}

// 每次 ffrdp_send **之前**调一次（含重试）⇒ 延迟从"交给协议"算起，不含应用侧被拒的等待 ✓
static void msg_stamp(uint8_t *buf, int len)
{
    if (!stamp_on() || len < TEST_MSG_OVERHEAD + 4) return;
    put32(buf + len - 4, app_us());
}

// 校验状态（每个线程一份）
typedef struct {
    uint32_t sent_msgs, sent_bytes;   // 已确认交给协议的消息数 / 字节数
    uint32_t recv_msgs, recv_bytes;   // 已校验通过的消息数 / 字节数
    uint32_t seq_base, seq_last;      // 对端 seq 的基准与最近一个
    int      seq_have;
    uint32_t seq_gap, seq_missing;    // 序号缺口次数 / 累计缺失条数
    uint32_t crc_err, len_err, partial_err;
    uint32_t log_seq, log_crc, log_len, log_part; // 每类错误的打印计数（限流用）
    // 应用在闸门上等了多久（只读 ✓）：从第一次被拒到最后被接受的那段 = 应用真实付出的代价 ✓
    //（重试的节拍由那次带超时的 recv 提供 ✓）。
    uint32_t send_retries;      // 被拒的总次数（同一条消息可能被拒多次 ✓）
    uint32_t send_wait_msgs;    // 等过（被拒 >= 1 次）的消息条数 ✓
    uint32_t send_wait_ms;      // 等待时长之和（ms ✓）
    uint32_t send_wait_max_ms;  // 单条最长等待（ms ✓）
    // ── A1：逐消息延迟（TEST_STAMP=1 时才有样本 ✓）──────────────────────────────
    uint32_t lat_n;             // 有效样本数（= 校验通过且时间戳合理 ✓）
    uint32_t lat_bad;           // 时间戳明显不合理 ⇒ 多半是**对端没开** TEST_STAMP ✓（要显式报，别静默 ✗）
    uint32_t lat_over;          // > TEST_LAT_MAX_MS 的样本
    uint32_t lat_max_us;
    uint64_t lat_sum_us;
    uint32_t lat_hist[TEST_LAT_BUCKETS];   // 100 µs 一档（AV 判据在 ms 尺度，但 lo 上要看亚毫秒 ✓）
} TEST_VERIFY;

static void verify_log(const char *name, const char *peer, const char *what,
                       uint32_t a, uint32_t b, uint32_t *slot)
{
    if (*slot < 3) {
        printf("[%s] VERIFY %s: %s (a=%u b=%u)\n", name, peer, what, a, b);
    } else if (*slot == 3) {
        printf("[%s] VERIFY %s: %s ... more than 3 times; further ones of the same kind are not printed one by one (see the exit summary)\n", name, peer, what);
    }
    (*slot)++;
}

// 从流里尽量多地解析出完整消息，返回消耗掉的字节数
static int msg_parse(TEST_VERIFY *v, const char *name, const char *peer, const uint8_t *s, int n)
{
    int off = 0, oh = msg_oh(), st = stamp_on() ? 4 : 0;
    while (n - off >= oh) {
        uint32_t len = get32(s + off), seq = get32(s + off + 4);
        if (len < (uint32_t)oh || len > TEST_STREAM_MAX) {
            // 长度不合法 ⇒ 流已经失步，无法可靠恢复，报一次并停止解析（正常时不该出现）
            verify_log(name, peer, "bad length, stream lost sync", len, (uint32_t)TEST_STREAM_MAX, &v->log_len);
            v->len_err++;
            break;
        }
        if ((uint32_t)(n - off) < len) break;      // 这一条还没收齐，等下一轮
        // crc 的覆盖范围与改造前**逐字相同**（len-4-st 就是"len+seq+payload"，时间戳不在里面 ✓）
        if (crc32(s + off, (int)len - 4 - st) != get32(s + off + len - 4 - st)) {
            // 长度可信 ⇒ 边界还是对齐的，跳过这一条继续（不放弃整条流）
            verify_log(name, peer, "crc mismatch", seq, len, &v->log_crc);
            v->crc_err++;
            off += (int)len;
            continue;
        }
        if (!v->seq_have) { v->seq_have = 1; v->seq_base = v->seq_last = seq; }
        else if (seq != v->seq_last + 1) {
            uint32_t missing = seq - v->seq_last - 1;   // 中间缺了几条（回绕安全）
            v->seq_gap++; v->seq_missing += missing;
            verify_log(name, peer, "seq gap", v->seq_last, seq, &v->log_seq);
            v->seq_last = seq;
        } else v->seq_last = seq;
        if (st) {   // A1：这一条从"交给协议"到"校验通过"用了多久 ✓
            uint32_t d = app_us() - get32(s + off + len - 4);   // 32 位 µs 回绕 ⇒ 减法仍然对（延迟远小于 71 分钟 ✓）
            // 对端没开 TEST_STAMP 时，这 4 字节是载荷 ⇒ 读出来是垃圾（一般极大）⇒ 显式记一笔，
            // 不留"看起来正常的假样本" ✗。
            if (d > 60000000u) v->lat_bad++;
            else {
                uint32_t b = d / TEST_LAT_UNIT_US;
                v->lat_n++; v->lat_sum_us += d;
                if (d > v->lat_max_us) v->lat_max_us = d;
                if (b >= TEST_LAT_BUCKETS) v->lat_over++; else v->lat_hist[b]++;
            }
        }
        v->recv_msgs++; v->recv_bytes += len;
        off += (int)len;
    }
    return off;
}

// 分位数：按累加计数找"第 pct% 个样本落在哪个毫秒桶" ✓（向上取整，样本少时不会返回空桶 ✓）
static uint32_t lat_pct(const TEST_VERIFY *v, uint32_t pct)
{
    uint32_t total = v->lat_n, want, acc = 0, i;
    if (!total) return 0;
    want = (uint32_t)(((uint64_t)total * pct + 99) / 100);
    if (!want) want = 1;
    for (i = 0; i < TEST_LAT_BUCKETS; i++) { acc += v->lat_hist[i]; if (acc >= want) return i; }
    return TEST_LAT_BUCKETS;                     // 落进 over 桶 ✓
}

// 退出时打一次（不动判据：量具先只给人看 ✓；等真机基线出来再决定要不要立判据）
static void lat_print(const TEST_VERIFY *v, const char *name)
{
    if (!stamp_on()) return;
    if (!v->lat_n) {
        printf("[%s] latency: no samples (%s)\n", name,
               v->lat_bad ? "timestamp looked wrong on every message -> did the PEER also set TEST_STAMP=1 ?"
                          : "no message was verified");
        return;
    }
    printf("[%s] latency ms: n=%u p50=%.1f p95=%.1f p99=%.1f max=%.1f mean=%.2f | >%dms %u, bad_stamp %u%s\n",
           name, v->lat_n,
           lat_pct(v, 50) * (double)TEST_LAT_UNIT_US / 1000.0,
           lat_pct(v, 95) * (double)TEST_LAT_UNIT_US / 1000.0,
           lat_pct(v, 99) * (double)TEST_LAT_UNIT_US / 1000.0,
           v->lat_max_us / 1000.0, (double)v->lat_sum_us / (double)v->lat_n / 1000.0,
           TEST_LAT_MAX_MS, v->lat_over, v->lat_bad,
           v->lat_bad ? "  <- peer is probably missing TEST_STAMP=1 (both sides must set it)" : "");
}

// 对端是否已失联（协议侧：握手超时 / keepalive / FIN ⇒ ffrdp_isdead）＋"还没连上"时的应用级兜底。
// 连接风暴里 SYN 丢一次是正常的，而握手重传要等一个周期，2 s 往往不够 ⇒ 用 TEST_PEER_CONNECT_MS
// （默认 5 s）。**已连通的连接不走应用级静默**：那交给协议侧 idle_deadline（max(idle, 4×RTT)）✓ ——
// 2 s 一刀切曾在 1018-170041 把 72 条正常连接判死（当时排队延迟就有 3~4 s ✗）。
static int peer_connect_get(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TEST_PEER_CONNECT_MS");
        // p2p：打洞 + 信令下发链路本来就是秒级到几十秒（被动端要靠 sync 才发现链路）。
        // 这里若还用 5 s，就会不停重建上下文 ⇒ 每次重建都把正在打洞的 ffp2p 实例丢掉，
        // 永远连不上（实测日志：88 s 内重建 17 次、link 号一路 +1、sendto 0 次）。
        v = (e && *e) ? atoi(e) : (g_p2p_mode ? 90000 : TEST_PEER_CONNECT_MS);
    }
    if (v < 100) v = 100;
    return v;
}

static int peer_is_lost_preconnect(void *ffrdp, int handle, uint32_t tick_recv)
{
    if (ffrdp_isdead(ffrdp, handle)) return 1;
    return ffrdp_ts_diff(get_timestamp32_ms(), tick_recv) > peer_connect_get();
}

// 一条连接上的应用循环：ffrdp/handle/peer 由调用方给（服务端一个上下文要同时跑 N 条 ✓）；
// 返回 1 = 这条断了（客户端据此重建 ✓）、返回 0 = 收到 quit；owns_ctx=1 的那条负责 ffrdp_exit ✓。
struct link_arg {
    void           *ffrdp;
    int             handle;
    const TEST_PEER *peer;
    int             is_server;
    int             owns_ctx;
    int             slot;        // 在服务端的 links[] 里占的名额（跑完要还 ✓）；栈上的那两条不用 ✓
    TEST_CRYPTO    *cr;          // 本端的加密实例（NULL = 不加密）
};

static int link_loop(struct link_arg *a)
{
    const TEST_PEER *peer = a->peer;
    const int      handle = a->handle;
    void          *ffrdp  = a->ffrdp;
    const uint32_t quota  = (uint32_t)*peer->send_speed * 1024; // 每秒允许发送的字节数，0 = 不限速
    int      send_max = *peer->send_size;
    uint8_t *sendbuf = NULL, *stream = NULL;
    uint32_t tick_dump, tick_recv = 0, tick_speed, tokens, rnd = 0x12345678u, seq = 1;
    uint32_t tick_msg_first = 0, msg_retries = 0;   // 只读（§26.30 ①-①）：这一条消息的首次尝试时刻 / 被拒次数 ✓
    // 单向档的发送端**一个应用字节都收不到** ⇒ 拿"收到首字节"当连通判据会每 5 s 判一次失联
    // （peer_is_lost_preconnect），而且 `!connected` 那支每轮还 usleep(1ms) ⇒ 吞吐被压到 ~1000 轮/s ✗。
    // 所以 --send_only 直接认为已连通；活不活只交给协议侧 ffrdp_isdead ✓
    int      ret, connected = g_send_only ? 1 : 0, stream_len = 0, msg_len = 0, max_payload, hb = 0, lost = 0;
    // ①-23：应用循环的账（只读 ✓）—— dump 里全是协议侧 ⇒ "谁在等"在应用这一格本来是空的 ✗。
    uint32_t loop_iters = 0, t_loop0 = 0, t_loop1 = 0, t_w;
    uint32_t rd_n = 0, rd_us = 0, re_n = 0, re_us = 0, rf_n = 0, rf_us = 0;
    uint32_t db_sent = 0, db_recv = 0, db_at = 0;  // 上次 dump 的收发字节数/时刻：算这一段窗口的吞吐 ✓
    TEST_VERIFY v;

    memset(&v, 0, sizeof(v));
    const int oh = msg_oh();                   // A1：TEST_STAMP=1 时 16，否则 12 ✓
    if (send_max < oh + 1) send_max = oh + 1;  // 至少装得下一条最小消息
    sendbuf = malloc((size_t)send_max);
    stream  = malloc(TEST_STREAM_MAX);
    if (!sendbuf || !stream) {
        printf("%s failed to allocate send or recv buffer !\n", peer->name);
        goto done;
    }

    // 加密：本方向第一次发送前，先把 8 字节盐（明文）发出去 —— 之后的数据才走 ffc_crypt。
    // 盐没被接受之前**一条数据都不发**：否则盐就不是这个方向字节流的最前面 8 字节了，
    // 对端从第一帧起就会解错（而且没有任何报错，只表现为花屏/校验失败）。
    int      tx_salt_left = 0;
    uint8_t  tx_salt[FFC_SALT_LEN];
    if (a->cr && a->cr->fc && !g_recv_only) {
        int s = crypto_slot_get(a->cr, handle);  // 句柄 → 密码槽，别用句柄当下标
        if (s >= 0) {
            salt_make(tx_salt);
            ffc_set_salt(a->cr->fc, s, FFC_TX, tx_salt);
            tx_salt_left = FFC_SALT_LEN;
            CDBG("[crypto] TX salt handle=%d slot=%d %02x%02x%02x%02x%02x%02x%02x%02x\n",
                 handle, s, tx_salt[0], tx_salt[1], tx_salt[2], tx_salt[3],
                 tx_salt[4], tx_salt[5], tx_salt[6], tx_salt[7]);
        }
    }

    tick_dump  = get_timestamp32_ms();
    tick_recv  = tick_dump;  // 还没收到过数据 ⇒ 从这一刻起算
    tick_speed = tick_dump;
    tokens     = quota;      // 一开跑就有一个周期的额度，否则头 1 秒发不出去、平均速率会偏低
    while (!g_exit) {
        // 发送限速（令牌桶）：每 TEST_SPEED_INTERVAL_MS 把令牌补满一个周期的额度，
        loop_iters++;  // ①-23（只读 ✓）
        if (t_loop0 == 0) t_loop0 = app_us();
        t_loop1 = app_us();
        // 桶的上限就是这一个周期的量（不跨周期累积 ⇒ 不会攒出突发）。
        if (quota) {
            if (ffrdp_ts_passed(get_timestamp32_ms(), tick_speed, TEST_SPEED_INTERVAL_MS)) {
                tick_speed += TEST_SPEED_INTERVAL_MS;
                tokens      = quota;
            }
        }

        // 盐先走（不等待：被拒就下一轮再试，数据一条都不许越过它）
        if (tx_salt_left > 0) {
            int n = ffrdp_send(ffrdp, handle, (char*)tx_salt, tx_salt_left, 0);
            if (n == tx_salt_left) tx_salt_left = 0;
        }

        // ①-22：这个开关要放在"造消息"**之前** ✓（原来放后面 ⇒ 进循环体时 msg_len 已 >0 ⇒ 一次都不跑 ✗，实测踩过 ✓）。
        if (!g_idle_sec && !g_recv_only && g_app_burst > 1 && tx_salt_left == 0) {
            int k;
            for (k = 1; k < g_app_burst && !g_exit && msg_len == 0; k++) {
                int room = 1, maxp = send_max - oh;
                if (quota) {
                    if (tokens <= (uint32_t)oh) room = 0;
                    else if (tokens - (uint32_t)oh < (uint32_t)maxp) maxp = (int)(tokens - (uint32_t)oh);
                }
                if (room) msg_len = msg_build(sendbuf, send_max, seq, maxp, &rnd);
                if (msg_len <= 0) { msg_len = 0; break; }
                tick_msg_first = get_timestamp32_ms(); msg_retries = 0;
                msg_stamp(sendbuf, msg_len);                    // A1：延迟从"交给协议"算起 ✓
                ret = ffrdp_send(ffrdp, handle, (char*)sendbuf, msg_len, app_sendwait_get());
                {   int t = app_sendretry_get();   // ①-41 实验：被拒立刻重试（0 = 关 ✓）
                    while (ret < 0 && t-- > 0) ret = ffrdp_send(ffrdp, handle, (char*)sendbuf, msg_len, app_sendwait_get());
                }
                if (ret == msg_len) {
                    v.sent_msgs++; v.sent_bytes += (uint32_t)msg_len;
                    if (quota) tokens -= (uint32_t)msg_len;
                    seq++; msg_len = 0;
                } else if (ret > 0) {  // 不该发生（send 是原子的 ✓）：丢掉这条并留下告警
                    v.partial_err++; msg_len = 0; break;
                } else {  // 被拒 ⇒ 退出突发 ✓（应用不再空转 ✓）
                    v.send_retries++; msg_retries++; break;
                }
            }
        }
        if (!g_idle_sec && !g_recv_only && msg_len == 0) {  // 上一条已经发出去了，生成下一条（失败重试时必须原样重发，不能重新生成）
            // FFRDP_IDLE>0 ⇒ 压根不生成 ✓：应用层一个字节都不发，专门看协议自己会不会把连接判死 ✓
            int room = 1;
            max_payload = send_max - oh;
            if (quota) {
                if (tokens <= (uint32_t)oh) room = 0;  // 本周期额度装不下最小一条 ⇒ 这轮不发
                else if (tokens - (uint32_t)oh < (uint32_t)max_payload) max_payload = (int)(tokens - (uint32_t)oh);
            }
            if (room) msg_len = msg_build(sendbuf, send_max, seq, max_payload, &rnd);
            if (msg_len < 0) msg_len = 0;  // 不该发生；当作"这轮不发"，下一轮重来（绝不能留成负数）
            if (msg_len > 0) { tick_msg_first = get_timestamp32_ms(); msg_retries = 0; }   // 只读（§26.30 ①-①）：新一条的起点 ✓
        }

        if (msg_len > 0 && tx_salt_left == 0) {
            // 传 0（不等待）：这个测试的背压方式是"被拒就下一轮原样重试"，节拍由那次带超时的 recv 提供 ✓。
            msg_stamp(sendbuf, msg_len);  // A1：每次尝试前刷新 ⇒ 不含"被拒后干等"的那段 ✓
            ret = ffrdp_send(ffrdp, handle, (char*)sendbuf, msg_len, app_sendwait_get());
            {   int t = app_sendretry_get();  // ①-41 实验：被拒立刻重试（0 = 关 ✓）
                while (ret < 0 && t-- > 0) ret = ffrdp_send(ffrdp, handle, (char*)sendbuf, msg_len, app_sendwait_get());
            }
            if (ret == msg_len) {  // 整条被接受
                // 只读（§26.30 ①-①）：这条被拒过 ⇒ 把"从第一次尝试到被接受"的时长记下来 ✓
                if (msg_retries) {
                    uint32_t d = get_timestamp32_ms() - tick_msg_first;
                    v.send_wait_msgs++; v.send_wait_ms += d;
                    if (d > v.send_wait_max_ms) v.send_wait_max_ms = d;
                    msg_retries = 0;
                }
                v.sent_msgs++; v.sent_bytes += (uint32_t)msg_len;
                if (quota) tokens -= (uint32_t)msg_len;
                seq++; msg_len = 0;
            } else if (ret > 0) {  // 0 < ret < len：send 是原子的，这不该发生
                verify_log(peer->name, peer->peer, "partial send (ffrdp_send is atomic, this cannot happen)",
                           (uint32_t)ret, (uint32_t)msg_len, &v.log_part);
                v.partial_err++;
                msg_len = 0;  // 没法安全重发，丢掉这一条（并留下告警）
            }
            // ret == -1 / -2：队列满或连接已断 ⇒ 什么都不动，下一轮原样重试这一条
            else { v.send_retries++; msg_retries++; }   // 只读（§26.30 ①-①）：这一轮被拒了 ✓
        }

        if (stream_len < TEST_STREAM_MAX) {
            // 应用侧唯一的等待点：一有数据立刻返回，没有数据最多等 TEST_RECV_WAIT_MS。
            t_w = app_us();  // ①-23：应用侧唯一的等待点 ✓
            // 只发端本来就是"没数据可等"：这里若还按 g_recv_wait_ms(默认 10 ms) 阻塞，应用循环的节拍
            // 就被压成 100 轮/s ⇒ 16 KB × 100 = 1.6 MB/s 的硬上限（实测 lo 上只有 0.73 MB/s ✗，
            // 与协议无关，纯粹是量具自己挡住了）。改成非阻塞 + 50 us 短睡 ⇒ 上限 ~320 MB/s ✓
            ret = ffrdp_recv(ffrdp, handle, (char*)stream + stream_len, TEST_STREAM_MAX - stream_len,
                             g_send_only ? 0 : g_recv_wait_ms);   // ①-32b
            if (ret <= 0 && g_spin_us > 0) usleep((useconds_t)g_spin_us);   // ①-32b：没数据就短睡，别空转 ✓
            else if (ret <= 0 && g_send_only) usleep(50);                   // 只发端：自己的节拍别吃掉带宽
            {   uint32_t d = app_us() - t_w;   // ①-23："等到数据"与"空转到超时"分开记 ✓
                if (ret > 0) { rd_n++; rd_us += d; } else { re_n++; re_us += d; }
            }
            if (ret > 0) {
                // 这个方向最前面的 8 字节是明文盐（解密已在 DECRYPT 回调里做完）⇒ 读流时要丢掉，
                // 否则 msg_parse 会把盐当成消息头（表现为 crc/length 错乱）。
                // 注意：rx_skip 用**密码槽**索引（句柄不是下标 ⇒ 见 crypto_slot_get）。
                {
                    int d = crypto_rx_skip(a->cr, crypto_slot_get(a->cr, handle), ret);
                    if (d > 0) {
                        memmove((char*)stream + stream_len, (char*)stream + stream_len + d, (size_t)(ret - d));
                        ret -= d;
                    }
                }
                stream_len += ret;
                if (connected == 0) {
                    connected = 1;
                    printf("%s\n", peer->msg_up);
                }
                tick_recv = get_timestamp32_ms();
            }
        } else {
            t_w = app_us();    // ①-23：流满那条路（注释说"正常情况下到不了"✓，量一下 ✓）
            usleep(10 * 1000); // 流满了 ⇒ 这一轮没地方收；睡一下别空转（正常情况下到不了这里）
            rf_n++; rf_us += app_us() - t_w;
        }
        if (stream_len > 0) {  // 每轮都试着解析（不足一条时这个循环体不会进入）
            int used = msg_parse(&v, peer->name, peer->peer, stream, stream_len);
            if (used > 0) {
                memmove(stream, stream + used, (size_t)(stream_len - used));
                stream_len -= used;
            }
        }

        // 这里原来有一句 ffrdp_update()：协议现在由 lowlevel 的工作线程驱动 ✓，应用不需要它了。
        t_loop1 = app_us();  // ①-23（含 msg_parse ✓）
        if (g_idle_sec) {
            uint32_t nowi = get_timestamp32_ms();
            if (ffrdp_ts_diff(nowi, tick_dump) > 1000) {
                int      dead   = ffrdp_isdead(ffrdp, handle);
                uint32_t silent = nowi - tick_recv;
                printf("[%s] idle: conn=%d isdead=%d app_silent=%ums%s\n",
                       peer->name, handle, dead, (unsigned)silent,
                       (dead == 0 && silent > (uint32_t)TEST_PEER_SILENCE_MS)
                           ? "  <- the application-level silence would have been a false alarm; the protocol side did not declare it dead" : "");
                fflush(stdout);
                tick_dump = nowi;
                if (++hb % 5 == 0) {  // 每 5s 打一次协议状态（连接数 / 握手状态 / 计数器）
                    pthread_mutex_lock(&g_mutex); ffrdp_dump(ffrdp, -1, 0)   /* ①-8：打全表 —— 服务端 0 号内嵌槽的计数原来完全不可见 ✗ */; pthread_mutex_unlock(&g_mutex);
                }
            }
        // 断连判据分两种（原来只有 connected 那条 ⇒ **握手没完成的连接永远不判死** ✗：6 客户端那轮
        // c4/c6 卡在 HS_FAILED 后各空转 62 s、296,401,393 次 send 被拒，而且永远不会重连 ✓）：
        //   ① 应用侧：多久没字节（TEST_PEER_SILENCE_MS）—— 只对**一个字节都没收到过**的连接成立 ✓：
        //      1018-161146 里 client1/5/6 各挂着一条"协议连上了、但一个字节都没收到"的连接
        //      （对端那条链路的应用线程已经退出了 ⇒ 它的接收缓冲一直满着 190951/190976 ⇒ 每条 ack 都把
        //      窗口报成 0）。`connected` 只在真有字节送来时才置位 ⇒ 必须去掉这个前置条件才救得了它 ✓。
        //      ✗→✓ 但**已连通的连接不能再用这条 2 s 一刀切**（1018-170041：不限速 6 客户端把接收侧应用压住时
        //      排队延迟到了 rttm 3217 ms / max wait 4453 ms ⇒ 2 s 的静默是**正常的**，一刀切直接把正常连接判死：
        //      服务端 72 次 lost 全部来自它，客户端跟着重连 72 次 ✗）。已连通的交给 ②：协议侧 idle_deadline
        //      本来就是 max(idle_ms, 4×RTT) ⇒ 高延迟时自动放宽 ✓（这也是它当初写 4×RTT 的原因 ✓）。
        //   ② 协议侧：握手超时(HS_FAILED) / keepalive(4×RTT) / 首帧久等 ⇒ ffrdp_isdead ✓（与 connected 无关 ✓）
        } else if ((!connected && peer_is_lost_preconnect(ffrdp, handle, tick_recv)) || ffrdp_isdead(ffrdp, handle)) {
            // 判死原因必须分开打 ✓：应用层静默（peer_is_lost）与协议侧判死（ffrdp_isdead）以前在日志上
            // 长得一模一样，只能猜 ✗（1018-184324 的 c12~c15 就是"看着像服务器没了"，其实协议侧先判死）。
            // 协议侧到底是哪一支（keepalive / 收到 FIN / 握手超时）由 ffrdp.c 的 "[hs] ..." 行说明 ✓。
            {   int      dp     = ffrdp_isdead(ffrdp, handle);
                int      dr     = disc_reason(handle);   // 协议线程在 DISCONN 里记下的真实原因 ✓
                uint32_t silent = get_timestamp32_ms() - tick_recv;
                // 对端 FIN 干净关闭：句柄已被协议回收 ⇒ isdead 的 "1" 只表示"查不到这条连接"，
                // 不是失联 ⇒ 必须与超时判死分开打，否则收尾那一片 "lost !" 全是假警报 ✗。
                if (dr == FFRDP_DISCONN_PEER_FIN) {
                    printf("%s peer closed (FIN, handle %d) -- clean shutdown, not a loss (app silent %u ms)\n",
                           peer->peer, handle, (unsigned)silent);
                } else if (connected) {
                    printf("%s lost ! (handle %d; %s, app silent %u ms)\n", peer->peer, handle,
                           dr ? disc_name(dr) : (dp ? "protocol says dead" : "app-level silence"), (unsigned)silent);
                } else {
                    // 真实原因必须分开打 ✓：这句以前固定写"握手超时"，把 keepalive / 首帧久等 /
                    // 应用级宽限期全都盖成了同一句 ⇒ 排障时只能猜 ✗（实测踩过 ✓）。
                    printf("%s lost ! (handle %d; never connected; %s) -- %s, rebuild the context and retry\n",
                           peer->peer, handle,
                           dr ? disc_name(dr) : (dp ? "protocol says dead" : "app-level silence"),
                           dr ? "closed by the protocol layer (see the [hs] ... lines)"
                              : dp ? "protocol judged it dead (see the [hs] ... lines)"
                                   : "no byte from the peer within the connect grace");
                }
                // 干净关闭不刷 dump（那是噪音 ✓），只有真异常才留现场 ✓
                if (ffrdp && dr != FFRDP_DISCONN_PEER_FIN) {
                    printf("%s --- dump ---\n", peer->name); fflush(stdout);
                    ffrdp_dump(ffrdp, -1, 0);   /* ①-8：打全表 —— 服务端 0 号内嵌槽的计数原来完全不可见 ✗ */
                }
            }
            lost = 1;
            break;  // 这条连接完了；要不要重建由调用方决定 ✓
        } else if (!connected) {
            // 握手还没成（hs 进行中 / 已失败但上面还没轮到）：ffrdp_recv 在 HS_FAILED 时**立即**返回、
            // send 也立即被拒 ⇒ 这里不睡，整个循环就是一个死转的 CPU 核 ✗（实测 480 万次/s ✓）
            usleep(1000);
        }

        // 诊断打印改成**时间驱动**（原来挂在"收到数据"那一支里）：
        // 单向档的发送端一个应用字节都收不到 ⇒ 挂在那儿就永远不打 dump ⇒ 上行 resend/rtts/吞吐的
        // 采样点全没了 ✗。双向跑只是"检查时机"从"收到数据时"变成"每轮看表"，间隔与内容不变 ✓。
        // 而且节拍是**全局**的：ffrdp_dump(ffrdp, -1, 0) 打的是全表，服务端 N 个 link 线程
        // 各打一次 = N 份重复快照（同一时刻的 age 混在一起，统计脚本只能靠去重硬扛 ✗）。
        if (!g_idle_sec) {
            uint32_t nowd = get_timestamp32_ms();
            int do_dump = 0;
            pthread_mutex_lock(&g_mutex);
            // 必须走 ffrdp_ts_passed()：get_timestamp32_ms() 是 CLOCK_MONOTONIC 截断到 32 位，
            // 主机 uptime 一过 24.85 天（2^31 ms）它就是"负数"。而 g_dump_tick 初值 0 且只在这里
            // 播种 ⇒ 有符号比较下 `(int32_t)nowd - 0` 恒为负、永远 >= g_dump_ms 不成立，
            // g_dump_tick 于是永不播种 ⇒ 这一整块 status/dump **永久失效**（实测 home-server
            // uptime 375 天：连了一整轮、发了 11 MB，一条 [server] status 都没有 ✗）。
            // 助手把 0 当"早就过了"、差值用无符号 ⇒ 短 uptime 主机上的行为（首次立即打一次）逐字不变 ✓。
            if (ffrdp_ts_passed_or_zero(nowd, g_dump_tick, g_dump_ms)) { g_dump_tick = nowd; do_dump = 1; }
            pthread_mutex_unlock(&g_mutex);
            if (do_dump) {
                // 应用这一层的账**必须单独打**：ffrdp_dump 整块被 `#if FFRDP_DIAG` 包着，
                // Makefile 里默认 -DFFRDP_DIAG=0 ⇒ 上面那次 dump 一个字节都不会输出。
                // 现场就是"连上了、P2P 也稳、但看不出到底有没有数据在走" ⇒ 这一行自己数。
                // 顺带按"上次 dump 到现在"算这一段窗口的吞吐（Δbytes/Δms）：绝对值累加看不出
                // "现在到底跑多快"，尤其限速档（--send_speed）和掉速/回速的时候 ✗。
                uint32_t iv = db_at ? (uint32_t)(nowd - db_at) : 0;

                printf("[%s] status: tx %7.1f KB/s, rx %7.1f KB/s | sent %u msgs / %u B, recv %u msgs / %u B | "
                       "seq_gap %u(miss %u), crc_err %u, len_err %u, partial_err %u | %s | %u ms\n",
                       peer->name,
                       iv ? (double)(v.sent_bytes - db_sent) * 1000.0 / iv / 1024.0 : 0.0,
                       iv ? (double)(v.recv_bytes - db_recv) * 1000.0 / iv / 1024.0 : 0.0,
                       v.sent_msgs, v.sent_bytes, v.recv_msgs, v.recv_bytes,
                       v.seq_gap, v.seq_missing, v.crc_err, v.len_err, v.partial_err,
                       connected ? "connected" : "connecting", nowd);
                fflush(stdout);
                db_sent = v.sent_bytes;
                db_recv = v.recv_bytes;
                db_at   = nowd;
                pthread_mutex_lock(&g_mutex);
                ffrdp_dump(ffrdp, -1, 0)   /* ①-8：打全表 —— 服务端 0 号内嵌槽的计数原来完全不可见 ✗ */;
                pthread_mutex_unlock(&g_mutex);
            }
        }
    }

done:
    printf("[%s] verify: sent %u msgs / %u B, recv %u msgs / %u B | seq_gap %u (missing %u), crc_err %u, len_err %u, partial_err %u\n",
           peer->name, v.sent_msgs, v.sent_bytes, v.recv_msgs, v.recv_bytes,
           v.seq_gap, v.seq_missing, v.crc_err, v.len_err, v.partial_err);
    // §26.30 ①-①：应用侧在队列闸门上的等待（累计值 ✓；配合 ffrdp 那块的 refuse 分档看"谁挡的"✓）
    printf("[%s] app send gate: refused %u times, waited on %u msgs, %u ms total, %u ms max (retry = next loop, ~%dms)\n",
           peer->name, v.send_retries, v.send_wait_msgs, v.send_wait_ms, v.send_wait_max_ms, TEST_RECV_WAIT_MS);
    if (t_loop0) {   // ①-23：应用循环的账 —— "谁在等"的应用那一格 ✓
        uint32_t tot = t_loop1 - t_loop0;
        printf("[%s] app loop ①-23: %u iters over %u ms | recv-with-data %u (%u ms), recv-EMPTY %u (%u ms), stream-full %u (%u ms) | in recv %u%% of the loop, avg %u us/iter\n",
               peer->name, loop_iters, tot / 1000, rd_n, rd_us / 1000, re_n, re_us / 1000, rf_n, rf_us / 1000,
               tot ? (unsigned)((uint64_t)(rd_us + re_us + rf_us) * 100 / tot) : 0, loop_iters ? tot / loop_iters : 0);
    }
    lat_print(&v, peer->name);   // A1：TEST_STAMP=1 才打（默认关 ⇒ 与改造前逐字相同 ✓）
    if (v.crc_err || v.len_err || v.partial_err || v.seq_gap) {
        printf("[%s] verify: *** CHECK FAILED ***\n", peer->name);
    } else if (v.recv_msgs) {
        printf("[%s] verify: OK -- received %u messages, seq contiguous and crc all correct\n", peer->name, v.recv_msgs);
    } else if (g_send_only) {
        // 只发端没有入向数据 ⇒ 无接收可校验。仍打同一前缀，让"verify n/n"的统计不缺格 ✓
        // （上面那行里的 recv 0 是**预期**值，不是失败 ✓）
        printf("[%s] verify: OK -- send-only mode (no inbound application data; the peer checks seq/crc)\n", peer->name);
    }
    // ①-16：**退出时**也打一次全表 —— 对端走了之后就没有任何数据 ✗ ⇒ 收尾那一段在协议账上原本不存在（"账被输出时点挡住" ✓）；
    // 放在 verify 之后、close 之前 ⇒ 走 close 的场景也拿得到 ✓。
    if (ffrdp) {
        printf("[%s] --- exit dump (protocol counters; includes the teardown tail) ---\n", peer->name);
        fflush(stdout);
        pthread_mutex_lock(&g_mutex); ffrdp_dump(ffrdp, -1, 0); pthread_mutex_unlock(&g_mutex);
    }
    if (g_do_close && ffrdp) {
        // 主动关闭（验四次挥手）：ffrdp_close ⇒ 我方 FIN ⇒ 对端 FIN ⇒ 各自 DISCONN ✓；⚠️ hs:0 下没有 FIN（只做本地拆除 ✓）。
        int r = ffrdp_close(ffrdp, handle);
        int t0 = (int)get_timestamp32_ms();
        char tmp[512];
        printf("[%s] close(conn=%d) -> %d, waiting for the peer's FIN (up to 2000ms) ...\n", peer->name, handle, r);
        fflush(stdout);
        while (r == 0 && (int)get_timestamp32_ms() - t0 < 2000) {
            int rd = ffrdp_recv(ffrdp, handle, tmp, sizeof(tmp), 50);
            if (ffrdp_isdead(ffrdp, handle)) {
                printf("[%s] close: peer FIN received, connection closed, %d ms\n",
                       peer->name, (int)get_timestamp32_ms() - t0);
                break;
            }
            if (rd == 0) {
                printf("[%s] close: recv reported CLOSED, connection is gone\n", peer->name);
                break;
            }
        }
        if (r == 0 && !ffrdp_isdead(ffrdp, handle))
            printf("[%s] close: no peer FIN within 2s (peer already exited, or hs:0 => local teardown only)\n", peer->name);
        fflush(stdout);
    }
    // 服务端 link 线程退出时**必须**把句柄交回去 ✓（owns_ctx=0 ⇒ 上下文是共用的，协议表里那一格还活着 ✗）：
    // 原来只有 `g_do_close` 那条路才 close ⇒ 判 lost 退出的那条连接留在表里，再没有人调 ffrdp_recv ⇒
    // 它的接收缓冲一直满、每条 ack 都把窗口报成 0、还继续收对端的数据 ⇒ 对端 100 s 一个字节也发不出去
    // （1018-161146：服务端 conn 22 recv_size 卡在 190951/190976 从 age 2 s 到 105 s ✗）。
    else if (ffrdp && !a->owns_ctx && handle >= 0) ffrdp_close(ffrdp, handle);
    free(sendbuf);
    free(stream);
    if (a->owns_ctx) ffrdp_exit(ffrdp);  // 上下文归角色线程 ⇒ 只有它退 ✓
    return lost;
}

// 服务端：一条被 accept 的连接 = 一个 link 线程 ✓（这样服务端天然能同时服务 N 个客户端 ✓）
// ⚠️ 跑完必须把名额**还回去** ✗→✓：原来只在 pthread_create 成功时 nlink++，线程退出不还 ⇒ 一个服务端进程
//    累计最多起 TEST_MAX_LINK(16) 条 link 线程，之后即便连接槽位已经回收、协议照常接得上，测试程序也
//    不再给新连接起线程 ⇒ 客户端"握上手但收不到回显"（notes §26.101 四）。
// 1 = 这个**槽**上的线程已经跑完、等主线程收尸 ✓。下标就是槽位，**永远不移位** ✓。
static volatile int g_link_done[TEST_MAX_LINK];

static void* link_thread(void *param)
{
    struct link_arg *a = (struct link_arg*)param;
    link_loop(a);
    g_link_done[a->slot] = 1;  // 先置位再退出 ⇒ 主线程 join 得到"确实跑完了" ✓
    free(a);
    return NULL;
}

// 收掉已经跑完的 link 线程，把槽位还回去 ✓。只在 peer_thread 里调用（单线程访问 ✓）。
// ⚠️ 原来这里是"join 完把 links[] 往前挪一格"✗：`link_arg.slot` 是创建时记下的**下标**，挪动之后
//    仍在跑的线程写 `g_link_done[旧下标]`，而收尸扫的是新下标 ⇒ 那一格永远等不到 ⇒ nlink 只增不减。
//    实测（1018-162334，58 次 accept / 只有 21 条线程跑完）：nlink 钉在 16 ⇒ 之后每条新连接要么被
//    "too many live links" 当场关掉（客户端 1~2 s 一次重连 ✗），要么把 accept 队列塞满、句柄被丢弃
//    ⇒ 那条连接没人调 ffrdp_recv ⇒ 接收缓冲永久满、窗口永久 0（对端一条 100 s 发不动 ✗）。
//    改成"槽位固定、按槽记账"：既不挪动，也不需要段循环 ✓。
static void link_reap(pthread_t *links, int *live, int *nlink)
{
    int i;
    for (i = 0; i < TEST_MAX_LINK; i++) {
        if (live[i] && g_link_done[i]) {
            pthread_join(links[i], NULL);
            live[i] = 0; g_link_done[i] = 0;
            (*nlink)--;
        }
    }
}

// 角色入口：客户端 ⇒ 建上下文 + 跑唯一那条主连接（handle 0 ✓），丢了就重建 ✓；
// 服务端 ⇒ 只做"取句柄、起 link 线程"（主连接不参与收发 ✓），收到 quit 时 join 全部 link 线程 ✓。
static void* peer_thread(void *param)
{
    const TEST_PEER *peer = (const TEST_PEER*)param;
    void *ffrdp = NULL;
    pthread_t links[TEST_MAX_LINK];
    int live[TEST_MAX_LINK] = {0};  // 固定槽位：1 = 这一格有线程在跑（**不挪动** ⇒ link_arg.slot 永远对得上 ✓）
    int nlink = 0, i;
    int init_fail = 0;   // 连续 ffrdp_init 失败次数（配置串写错这类永久性失败不能一直重试）
    // 本端的加密实例（同进程的 server/client 各一份：角色相反 ⇒ 方向密钥映射相反）
    TEST_CRYPTO cr;
    crypto_init(&cr, peer->is_server);

    while (!g_exit) {
        if (!ffrdp) {
            {
                // v2 接口：角色进 scheme、smss/sfec 进配置串 ✓；FFRDP_HS（A/B 用）0 ⇒ 老路径、1 ⇒ 强制握手、不设 ⇒ 跟随默认 ✓。
                char params[512];
                const char *hs = getenv("FFRDP_HS");
                if (peer->url && peer->url[0]) {
                    // 完整 URL（p2p 等）：默认值由 URL 自己写，不再追加 mss/fec
                    snprintf(params, sizeof(params), "%s", peer->url);
                } else {
                    char addr[80];
                    snprintf(addr, sizeof(addr), "%s:%d", peer->ip, *peer->port);
                    snprintf(params, sizeof(params), "%s://%s,mss:1280,fec:0%s",
                             peer->is_server ? "ffrdps" : "ffrdpc", addr,
                             (hs && *hs) ? (atoi(hs) ? ",hs:1" : ",hs:0") : "");
                }
                printf("%s ffrdp_init: %s\n", peer->name, params);   // 排查用：实际配置进日志 ✓
                fflush(stdout);
                ffrdp = ffrdp_init(params, on_event, &cr);   // cbctx = 本端的加密实例
                /* p2p 的 init 只创建、不建链：凭证与起链都走 ffrdp_set（--dtoken= 不拼回 URL）。
                 * set 失败按 init 失败处理 —— 否则 link_loop 会等一条永远不会来的链路。 */
                if (ffrdp && p2p_start_by_set(ffrdp, params, peer->name) != 0) {
                    ffrdp_exit(ffrdp);
                    ffrdp = NULL;
                }
                /* 一直重试会把**永久性**失败伪装成"链路不好"：配置串里的地址解析不了时，
                 * 这里每 100 ms 重来一轮（一轮评测上千次），摘要里只剩 0.00 MB/s 与"重连 N 次"。
                 * 连续 3 次建不起来就直接退出：评测脚本按非零退出码判失败，比一串 0 可读。 */
                if (!ffrdp) {
                    if (++init_fail >= 3) {
                        printf("<2> %s: ffrdp_init 连续 %d 次失败（最后一次参数: %s）⇒ 退出\n",
                               peer->name, init_fail, params);
                        fflush(stdout);
                        exit(3);
                    }
                } else {
                    init_fail = 0;
                }
            }
            if (!ffrdp) { usleep(100 * 1000); continue; }
        }

        if (!peer->is_server) {
            // 客户端：只有主连接（handle 0 ✓）⇒ 直接在本线程里跑 ✓
            struct link_arg a;
            a.ffrdp = ffrdp; a.handle = 0; a.peer = peer; a.is_server = 0; a.owns_ctx = 1;
            a.slot = -1; a.cr = &cr;
            // ⚠️ owns_ctx=1 ⇒ link_loop 自己已经 ffrdp_exit ⇒ 这里**绝不能再退一次**（再退一次会在进程退出时 SIGSEGV ✗）。
            link_loop(&a);
            ffrdp = NULL;
            if (g_exit) break;
            continue;  // 断了 ⇒ 重建（原来的行为 ✓）
        }

        // ⚠️ hs:0（老路径）下协议**不发 ACCEPT** ⇒ 服务端的应用句柄就是 0，必须照旧直接在 0 号上收发 ✓。
        if (!g_use_hs) {
            struct link_arg a;
            a.ffrdp = ffrdp; a.handle = 0; a.peer = peer; a.is_server = 1; a.owns_ctx = 1;
            a.slot = -1; a.cr = &cr;
            link_loop(&a);  // 同上：exit 由它负责 ✓
            ffrdp = NULL;
            if (g_exit) break;
            continue;  // 断了 ⇒ 重建（老路径的老行为 ✓）
        }

        // 服务端：取一个 accept 句柄 ⇒ 起一条 link 线程 ✓
        {   int h = accept_pop();
            if (h < 0) { usleep(5 * 1000); continue; }
            link_reap(links, live, &nlink);  // 先收掉跑完的 ⇒ 槽位还回来 ✓
            for (i = 0; i < TEST_MAX_LINK && live[i]; i++);  // 第一个空槽（槽位固定 ⇒ 与 slot 同一个编号 ✓）
            if (i < TEST_MAX_LINK) {
                struct link_arg *a = (struct link_arg*)malloc(sizeof(*a));
                if (a) {
                    a->ffrdp = ffrdp; a->handle = h; a->peer = peer; a->is_server = 1; a->owns_ctx = 0;
                    a->slot = i; a->cr = &cr; g_link_done[i] = 0;
                    if (pthread_create(&links[i], NULL, link_thread, a) == 0) { live[i] = 1; nlink++; }
                    else free(a);
                }
            } else {
                // 真的同时 16 条在跑（不是名额泄漏 ✓）⇒ 这条只能放弃；**关掉**它，别让对端干等 ✗
                printf("%s: too many live links (%d), closing handle %d\n", peer->name, nlink, h); fflush(stdout);
                ffrdp_close(ffrdp, h);
            }
        }
    }

    for (i = 0; i < TEST_MAX_LINK; i++) if (live[i]) pthread_join(links[i], NULL);   // 槽位固定 ⇒ 按槽 join ✓
    if (ffrdp) {
        // ①-16b：上下文拆掉**前一刻**再打一次 —— link_loop 退掉后就再没有 dump 触发 ✗，而低层还在转 ⇒ 账打到这里才闭合 ✓。
        printf("[%s] --- final dump (right before ffrdp_exit) ---\n", peer->name);
        fflush(stdout);
        pthread_mutex_lock(&g_mutex); ffrdp_dump(ffrdp, -1, 0); pthread_mutex_unlock(&g_mutex);
        ffrdp_exit(ffrdp);  // 只有"上下文还开着"的那条路才需要退 ✓
    }
    if (cr.fc) { ffc_free(cr.fc); cr.fc = NULL; }  // 协议线程已停 ⇒ 之后不会再有回调 ✓
    return NULL;
}

// 崩溃时把调用栈打到 stderr ✓：本程序的偶发段错误（lo 上 CPU 高压时约 1/18，git HEAD 同样复现 ⇒
// 是既有竞态）在 gdb 下反而不出现（时序改变）⇒ 只能让崩溃现场自己把栈吐出来。
// 配 -rdynamic 编译才有函数名；没有的话地址也能用 `addr2line -e test_ffrdp <地址>` 还原 ✓。
#if TEST_HAVE_BACKTRACE
static void crash_handler(int sig)
{
    void *bt[40];
    int   n = backtrace(bt, (int)(sizeof(bt) / sizeof(bt[0])));
    fprintf(stderr, "\n[crash] signal %d (%s) -- backtrace:\n", sig, strsignal(sig));
    backtrace_symbols_fd(bt, n, 2);
    fflush(stderr);
    _exit(128 + sig);
}
#endif

int main(int argc, char *argv[])
{
    int server_en = 0, client_en = 0, i;
    pthread_t hserver = 0, hclient = 0;
    char *str;

    // stdout 一进文件/管道就是全缓冲 ⇒ 进程被 kill、或用 pkill 收尾时，最后那**整块
    // ffrdp_dump（判死现场）会一起丢掉。实测 p2p 那两份日志就是这样：`--- dump ---` 打出来了，
    // 后面的计数器一行都没有，于是"发了多少 / 收了多少 / 谁丢的"全都没法判断 ✗。
    // 这里直接改成行缓冲，不依赖调用方记不记得加 stdbuf。
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    if (argc <= 1) {
        const char *prog = argv[0] ? argv[0] : "test_ffrdp"; // 按调用名打印：重命名、软链、绝对路径都对得上
        printf("ffrdp test program - v%s\n", TEST_VERSION);
        printf("usage: %s [--server[=ip:port]] [--client[=ip:port]]\n", prog);
        printf("%*s[--server_max_send_size=N] [--client_max_send_size=N] [--send_speed=N]\n",
               (int)strlen(prog) + 7, ""); // 7 = strlen("usage: ")，让接续行与上面那个括号对齐
        printf("%*s[--dump_ms=N] [--send_only | --recv_only]\n", (int)strlen(prog) + 7, "");
        printf("\n");
        printf("  --server[=ip:port]            run as server    (default 0.0.0.0:8000)\n");
        printf("  --client[=ip:port]            run as client    (default 127.0.0.1:8000)\n");
        printf("    either may instead be a *onffp2p:// URL - see the ffp2p section below\n");
        printf("  --server_max_send_size=N      server max bytes per message (default 16384)\n");
        printf("  --client_max_send_size=N      client max bytes per message (default 16384)\n");
        printf("  --send_speed=N                limit this process to N KB/s (default 0 = unlimited)\n");
        printf("  --dump_ms=N                   print the diagnostic dump every N ms (default 10000)\n");
        printf("  --send_only                   send only: no inbound application data is expected\n");
        printf("  --recv_only                   receive only: never send application data\n");
        printf("\n");
        printf("  every message is [len][seq][payload][crc32] and is checked at the receiver:\n");
        printf("  seq continuity + crc + no partial send; a summary is printed at exit.\n");
        printf("  the two roles may be given together (self test on one host) - the send rate\n");
        printf("  limit then applies to both; type 'quit' or 'exit' to stop: only that way prints\n");
        printf("  the verify summary (Ctrl+C ends the process without it); a diagnostic dump is\n");
        printf("  printed every 10 s.\n");
        printf("\n");
        printf("  -- ffrdp over ffp2p (NAT traversal) --\n");
        printf("  the p2p URL takes the place of ip:port, so --server=/--client= becomes a\n");
        printf("  parameter list (needs a build with libffp2p, FFRDP_WITH_FFP2P=1):\n");
        printf("  ffrdponffp2p://<signal>          = server (no '@')\n");
        printf("  ffrdponffp2p://<uuid>@<signal>   = client ('<uuid>' is the PEER's uuid)\n");
        printf("  ⚠ the role comes from the URL, so it must match the switch -- a mismatch is\n");
        printf("    refused at startup (--server= wants no '@', --client= wants one).\n");
        printf("\n");
        printf("    --server=ffrdponffp2p://<signal> --dtoken=<srv token>\n");
        printf("    --client=ffrdponffp2p://<uuid_srv>@<signal> --dtoken=<cli token>\n");
        printf("  --dtoken= never goes into the URL: after ffrdp_init it is handed over with\n");
        printf("  ffrdp_set(ctx, \"dtoken\", tok), then the link is started with\n");
        printf("  ffrdp_set(ctx, \"i_state\", \"1\") -- p2p init only creates, it does not connect.\n");
        printf("\n");
        printf("  <signal> is the signaling host[:port]; the scheme may be omitted and then\n");
        printf("  defaults to https (port 443). Plaintext must be explicit: http://host[:port]\n");
        printf("  (port 80). e.g. ffp2p.nat100.top, 127.0.0.1:8080 (= https),\n");
        printf("  http://127.0.0.1:8080 (= plain). local:<own uuid> may be\n");
        printf("  omitted when dtoken: is given -- the library asks the server for it once\n");
        printf("  (one extra vnet.sync before the worker starts).\n");
        printf("  (product code: the same two ffrdp_set calls; --dtoken= is just a shortcut\n");
        printf("  so the token does not have to be typed into the URL on the command line.)\n");
        printf("  more keys follow comma separated: mss:1200 (recommended - a full 1500\n");
        printf("  frame fragments over srflx), local:<own uuid>, stun:host:port, bind:IP,\n");
        printf("  port:N (fixed local UDP port), i_debug:1 (ffp2p per-round log).\n");
        printf("\n");
        printf("  both uuids must already be registered on the signaling server (device.add), or\n");
        printf("  sync fails with 1004 unknown peer / 1005 quota full / 1007 peer offline.\n");
        printf("  each end also needs its dtoken (the token device.add returned for THAT uuid),\n");
        printf("  otherwise sync fails with 1002 unauthorized.\n");
        printf("  punching needs seconds to tens of seconds: the \"not connected yet\" grace is\n");
        printf("  90 s in this mode, and the dump shows state connecting until it is through.\n");
        printf("\n");
        printf("  self test on one host (both roles at once, different uuids; a single\n");
        printf("  --dtoken= would be shared by both ends, so give each end its own comma key):\n");
        printf("    ./test_ffrdp --server=\"ffrdponffp2p://http://127.0.0.1:8080,local:a1,dtoken:<a1 tok>\" \\\n");
        printf("                 --client=\"ffrdponffp2p://a1@http://127.0.0.1:8080,local:b2,dtoken:<b2 tok>\"\n");
        printf("  or run ./test_ffp2p.sh <this binary> [user@host] for the scripted smoke test\n");
        printf("  (same host by default; with user@host the server side runs over ssh; the script\n");
        printf("  takes the two tokens via LOCAL_DTOKEN / PEER_DTOKEN and the server via SIGNAL=\n");
        printf("  host:port; dtoken: is inserted into the URLs it builds).\n");
        printf("\n");
        return 0;
    }

    for (i=1; i<argc; i++) {
        if (strstr(argv[i], "--server=") == argv[i]) {
            server_en = 1;
            if (strcmp(argv[i] + 9, "") != 0) {
                // 含 "://" ⇒ 完整 URL（如 ffrdponffp2p://<uuid>@host,...）：不拆 ip:port，原样用
                if (strstr(argv[i] + 9, "://")) snprintf(server_url, sizeof(server_url), "%s", argv[i] + 9);
                // snprintf 而不是 strncpy：源串可能比目标长 ⇒ strncpy 会填满 32 字节而不留结尾的 0（-O2 下 -Wstringop-truncation 拦下 ✓）。
                else snprintf(server_bind_ip, sizeof(server_bind_ip), "%s", argv[i] + 9);
            }
        } else if (strstr(argv[i], "--client=") == argv[i]) {
            client_en = 1;
            if (strcmp(argv[i] + 9, "") != 0) {
                if (strstr(argv[i] + 9, "://")) snprintf(client_url, sizeof(client_url), "%s", argv[i] + 9);
                else snprintf(client_cnnt_ip, sizeof(client_cnnt_ip), "%s", argv[i] + 9);
            }
        } else if (strcmp(argv[i], "--server") == 0) {
            server_en = 1;
        } else if (strcmp(argv[i], "--client") == 0) {
            client_en = 1;
        } else if (strstr(argv[i], "--server_max_send_size=") == argv[i]) {
            server_max_send_size = atoi(argv[i] + 23);
        } else if (strstr(argv[i], "--client_max_send_size=") == argv[i]) {
            client_max_send_size = atoi(argv[i] + 23);
        } else if (strstr(argv[i], "--send_speed=") == argv[i]) {
            send_speed = atoi(argv[i] + 13);
        } else if (strcmp(argv[i], "--send_only") == 0) {
            g_send_only = 1;
        } else if (strcmp(argv[i], "--recv_only") == 0) {
            g_recv_only = 1;
        } else if (strstr(argv[i], "--dump_ms=") == argv[i]) {
            g_dump_ms = atoi(argv[i] + 10);
            if (g_dump_ms < 100) g_dump_ms = 100;   // 再小就是自残：一次 dump 要遍历全表 ✗
        } else if (strstr(argv[i], "--dtoken=") == argv[i]) {
            // p2p 专用：init 之后用 ffrdp_set(ctx,"dtoken",tok) 下发，**不拼进 URL**。
            // 同机双端自测时两端共用这一个 token，要各给各的请写 URL 里的逗号键。
            snprintf(g_dtoken, sizeof(g_dtoken), "%s", argv[i] + 9);
        } else if (strstr(argv[i], "--key=") == argv[i]) {
            if (key_parse_hex(argv[i] + 6, g_key) != 0) {
                printf("✗ --key= must be 64 hex chars (32 bytes); encryption stays off\n");
            } else g_key_set = 1;
        }
    }
    {   // 环境变量形式（脚本里方便）：FFRDP_KEY=<64 hex>；命令行给了就以命令行为准
        const char *ke = getenv("FFRDP_KEY");
        if (!g_key_set && ke && *ke) {
            if (key_parse_hex(ke, g_key) != 0) printf("✗ FFRDP_KEY must be 64 hex chars (32 bytes); encryption stays off\n");
            else g_key_set = 1;
        }
    }
    if (g_key_set) {
        int st = ffc_selftest();
        printf("encryption          : on, backend %s, selftest %s\n",
               ffc_backend(), st ? "FAILED (do not trust the numbers below)" : "ok");
        if (st) g_key_set = 0;   // 实现自检不过就别加密：宁可明文，也别发出一堆对端解不开的字节
    }

    strtok_r(server_bind_ip, ":", &str); if (str && *str) server_bind_port = atoi(str);
    strtok_r(client_cnnt_ip, ":", &str); if (str && *str) client_cnnt_port = atoi(str);
    {   // --dtoken= 只对 p2p 有意义：至少一条 URL 得是 ffrdponffp2p://（真正下发在 peer_thread）
        if (g_dtoken[0] &&
            strncmp(server_url, "ffrdponffp2p://", 15) != 0 &&
            strncmp(client_url, "ffrdponffp2p://", 15) != 0) {
            printf("✗ --dtoken= 只用于 ffrdponffp2p:// ；--server=/--client= 里没有 p2p URL\n");
            return 1;
        }
    }
    g_p2p_mode = (server_url[0] || client_url[0]) ? 1 : 0;   // 影响"还没连上"的宽限期（见 peer_connect_get）
    // 参数合法性：URL 的 scheme 与 --server/--client 必须同角色（见 url_check_role 的注释）。
    // 这里直接退出：角色错位的进程只会白跑一轮、还留下一份看着"哪儿都对"的日志。
    if (url_check_role(server_url, 1) != 0 || url_check_role(client_url, 0) != 0) return 1;
    {   // 两个验收开关（都不设 ⇒ 与以前完全一样 ✓）
        const char *si = getenv("FFRDP_IDLE");
        const char *sc = getenv("FFRDP_CLOSE");
        if (si && *si) g_idle_sec = atoi(si);
        {   const char *sh = getenv("FFRDP_HS");
            if (sh && *sh) g_use_hs = atoi(sh) ? 1 : 0;   // 与 ffrdp_init 拼串时的判断保持同一口径 ✓
        }
        if (sc && *sc) g_do_close = atoi(sc) ? 1 : 0;
        {   const char *rw = getenv("TEST_APP_RECVWAIT_MS");   // ①-32b
            const char *su = getenv("TEST_APP_SPIN_US");
            if (rw && *rw) { g_recv_wait_ms = atoi(rw); if (g_recv_wait_ms < 0) g_recv_wait_ms = 0; }
            if (su && *su) { g_spin_us = atoi(su); if (g_spin_us < 0) g_spin_us = 0; }
            if (g_recv_wait_ms != TEST_RECV_WAIT_MS || g_spin_us)
                printf("app recv wait       : %d ms, spin %d us when idle (diagnostic; default %d ms / 0)\n",
                       g_recv_wait_ms, g_spin_us, TEST_RECV_WAIT_MS);
        }
        {   const char *sb = getenv("TEST_APP_BURST");   // ①-22：应用侧突发上限（0/不设 = 旧行为 ✓）
            if (sb && *sb) { g_app_burst = atoi(sb); if (g_app_burst < 0) g_app_burst = 0; }
            if (g_app_burst > 1) printf("app burst           : %d messages per recv tick (diagnostic; default 1 = old behaviour)\n", g_app_burst);
        }
        {   int ps = peer_connect_get();
            if (ps != TEST_PEER_CONNECT_MS)
                printf("app connect grace   : %d ms without a byte before the first connect => rebuild the context (diagnostic; default %d ms)\n",
                       ps, TEST_PEER_CONNECT_MS);
        }
        if (g_idle_sec > 0) printf("idle mode           : on (no application data; only checks that keepalive does not misfire)\n");
        if (g_do_close)     printf("close on exit       : on (calls ffrdp_close before exit; checks the four-way handshake)\n");
    }
    printf("send_speed          : %d KB/s%s\n", send_speed, send_speed ? "" : " (unlimited)");
    if (g_send_only) printf("direction           : send only (no inbound application data expected)\n");
    if (g_recv_only) printf("direction           : receive only (this side never sends application data)\n");
    if (g_dump_ms != TEST_DUMP_INTERVAL_MS) printf("dump interval       : %d ms\n", g_dump_ms);
    if (server_en) {
        printf("server bind ip      : %s\n", server_bind_ip      );
        printf("server bind port    : %d\n", server_bind_port    );
        printf("server_max_send_size: %d\n", server_max_send_size);
    }
    if (client_en) {
        printf("client connect ip   : %s\n", client_cnnt_ip      );
        printf("client connect port : %d\n", client_cnnt_port    );
        printf("client_max_send_size: %d\n", client_max_send_size);
    }

    crc32_init();
#if TEST_HAVE_BACKTRACE
    signal(SIGSEGV, crash_handler);   // 偶发段错误 ⇒ 至少留下栈（见 crash_handler）
    signal(SIGBUS,  crash_handler);
    signal(SIGABRT, crash_handler);
#endif
    pthread_mutex_init(&g_mutex, NULL);
    if (server_en) pthread_create(&hserver, NULL, peer_thread, (void*)TEST_PEER_SERVER);
    if (client_en) pthread_create(&hclient, NULL, peer_thread, (void*)TEST_PEER_CLIENT);

    // 退出只认 quit / exit，或 stdin 结束（Ctrl+D、管道关闭）—— 后者在脚本里跑很有用。
    while (!g_exit) {
        char cmd[256];
        // %255s：宽度必须比缓冲区小一个字节 ⇒ 否则 256 字符的输入会把那个 NUL 写到栈上（ASAN 就是这么报的 ✓）。
        if (scanf("%255s", cmd) != 1) break;
        if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0) g_exit = 1;
    }

    if (hserver) pthread_join(hserver, NULL);
    if (hclient) pthread_join(hclient, NULL);
    pthread_mutex_destroy(&g_mutex);
    return 0;
}
