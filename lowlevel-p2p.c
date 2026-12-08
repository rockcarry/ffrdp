/* lowlevel-p2p.c —— ffrdp on ffp2p 的传输后端（**库托管数据面**）。
 *
 * 和 lowlevel-udp.c 的关系：同一个 lowlevel.h 接口的两个实现，互不依赖、无共享状态。
 * 本后端不建 socket、不接管 fd：
 *   · 发送 → ffp2p_client_send()：走打洞腿还是中继腿由库决定（i_dual=1 时库自己双发、
 *     按 seq 去重、按判据回退），ffrdp 不需要知道当前用哪条腿；
 *   · 接收 ← FFP2P_EVENT_DATA：库交付的**业务载荷**（两条腿同一个字节），没有来源地址；
 *   · 链路就绪 ← FFP2P_EVENT_CONNECTED。
 *
 * 线程模型（这是本文件唯一需要小心的地方）：库的回调跑在**库自己的 worker 线程**上，而
 * lowlevel.h 要求 RECV/TIMER 只在本后端自己的线程上、一次一个。两者之间只用一个定长队列 +
 * 唤醒 socket 连接：库线程只做"拷进队列 + 叫醒"，交付与协议逻辑全部落在本线程。
 * 队列满就丢（与内核收包缓冲满同义）并记账 —— 上层是可靠传输，丢的包由重传补。
 *
 * 链路就绪回调也走同一个队列（不是在库的回调里直接调）：协议层此刻要发第一个 SYN，
 * 而那是"调回库的 send"，从库的回调线程里做就是重入。
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include "socket.h"
#include "utils.h"
#include "lowlevel.h"

/* libffp2p 0.7 起公开头文件装在 include/libffp2p/ffp2p.h；更早的 SDK 装在
 * include/ffp2p/ffp2p.h。两种布局都认，换个 SDK 不至于直接编不过。 */
#if defined(__has_include)
#  if __has_include(<libffp2p/ffp2p.h>)
#    include <libffp2p/ffp2p.h>
#  elif __has_include(<ffp2p/ffp2p.h>)
#    include <ffp2p/ffp2p.h>
#  endif
#else
#  include <libffp2p/ffp2p.h>
#endif

/* libffp2p 的业务载荷上限：punch.h 的 PUNCH_MAX_PAYLOAD = 1400；帧层加密（i_p2p_crypto=1，
 * **本后端默认开启**）时应用侧收到 FFP2_MAX_APP_PAYLOAD = 1400 - 16 = 1384。
 * 刻意**不 include punch.h**（那是私有头，换个 SDK 布局就编不过）：数值变了这里跟着改，
 * 而钳制点会打一行日志，现场立刻能看出两端用的上限。 */
#define P2P_PAYLOAD_MAX        1400
#define P2P_PAYLOAD_MAX_CRYPTO 1384
/* ffrdp 帧 = 4 字节帧头 + mss（FEC 帧再 + 2 字节尾） */
#define P2P_FRAME_RESERVE      6

/* 接收队列深度：与 UDP 后端依赖的内核收包缓冲同量级（64 帧）。
 * 它是"库线程比本线程快"的余量，不是吞吐旋钮 —— 队满丢包会被记账并由协议重传补上。 */
#define P2P_RX_SLOTS 64

#define P2P_PEER_TEXT_MAX 32

/* i_p2p_crypto 的取值：返回指向值（冒号之后）的指针，没写这个键返回 NULL。
 *
 * 按 ',' 切 token、键名**整体**比较，不用 strstr 子串匹配：后者会让 "i_p2p_crypto:10" 之类也
 * 命中；而少了 i_ 前缀的 "p2p_crypto:1" 库根本不认（落到未知键），只按"出现过 p2p_crypto"
 * 判断就会出现"mss 按加密收窄、线上仍是明文"这种自相矛盾。多个同名键以**最后**一个为准 ——
 * 与库 parse_params 的顺序覆盖行为一致。 */
static const char *p2p_crypto_value(const char *params)
{
    const char *p   = params;
    const char *val = NULL;

    if (!params) return NULL;
    while (*p) {
        const char *end;
        size_t      n;

        while (*p == ' ' || *p == ',') p++;  // 串首与空 token（"a,,b"）都跳过
        if (!*p) break;
        end = strchr(p, ',');
        if (!end) end = p + strlen(p);
        n = (size_t)(end - p);
        if (n >= 13 && memcmp(p, "i_p2p_crypto:", 13) == 0) val = p + 13;
        p = (*end) ? end + 1 : end;
    }
    return val;
}

/* 帧层加密的有效开关：**缺省 = 开** —— 库自己的缺省是 0（FFP2 明文帧），产品侧要反过来。 */
static int p2p_crypto_on(const char *params)
{
    const char *v = p2p_crypto_value(params);
    return (!v || atoi(v) != 0);
}

enum { P2P_MSG_DATA = 0, P2P_MSG_LINK = 1 };

typedef struct {
    int     kind;                      // P2P_MSG_DATA / P2P_MSG_LINK
    int     len;
    int     via_relay;
    char    peer[P2P_PEER_TEXT_MAX];   // 只有 LINK 用
    uint8_t data[FFRDP_LOWLEVEL_FRAME_MAX];
} P2P_RX_SLOT;

typedef struct {
    int  (*send )(void *fl, uint64_t addr, uint8_t *buf, int len);
    int  (*timer)(void *fl, uint32_t deadline_ms);
    void (*exit )(void *fl);

    void              *p2p;            // ffp2p 实例（start() 之后非 NULL）
    char              *params;         // init 的 params 副本（start() 才把它交给库）
    FFRDP_LOWLEVEL_CB  callback;
    void              *cbctx;
    FFRDP_P2P_LINK_CB  link_cb;
    void              *link_user;

    P2P_RX_SLOT        q[P2P_RX_SLOTS];
    int                q_head;
    int                q_count;
    pthread_mutex_t    qlock;
    uint32_t           rx_drop;        // 队满丢掉的包数

    int                notify;         // 自连回环 UDP socket：跨线程叫醒用
    int                asleep;
    pthread_mutex_t    lock;           // 守着 deadline 与 asleep（两者都跨线程写）
    uint32_t           deadline;
    int                closing;        // exit/stop 之后库的回调不能再入队
    int                link_up;        // 本次连接是否已向上层报过 LINK（切腿不重报）
    pthread_mutex_t    plock;          // 守着 p2p 句柄与 dtoken：stop()/start() 与 send() 可能并发
    char               dtoken[128];    // ffrdp_set("dtoken") 下发的设备凭证（下一次 start 才用）

    uint32_t           tx_fail;        // ffp2p_client_send 没送出去的帧数
    int                tx_fail_last;   // 最近一次的原因（-1 = 库还没连上）

    MOD_THREAD         mthread;
} P2P_LOWLEVEL;

// 唤醒 socket：绑回环端口再 connect 到自己 ⇒ 写一个字节就让它可读（connect 后别人塞不进来）。
static int ffrdp_p2p_wakeup_create(P2P_LOWLEVEL *p)
{
    struct sockaddr_in lo  = {};
    socklen_t          len = sizeof(lo);
    int                fd  = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

    if (fd < 0) return -1;
    socket_setopt(fd, "nonblock_io", 1);   // 调用方不能因为队列满而阻塞
    // 它一辈子只传唤醒字节 ⇒ 请求 4 KB 就够（内核默认值那一对是白占）。
    socket_setopt(fd, "send_buffer", 4096);
    socket_setopt(fd, "recv_buffer", 4096);
    lo.sin_family      = AF_INET;
    lo.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    lo.sin_port        = 0;
    if (bind(fd, (struct sockaddr*)&lo, sizeof(lo)) != 0)     { closesocket(fd); return -1; }
    if (getsockname(fd, (struct sockaddr*)&lo, &len) != 0)    { closesocket(fd); return -1; }
    if (connect(fd, (struct sockaddr*)&lo, sizeof(lo)) != 0)  { closesocket(fd); return -1; }
    p->notify = fd;
    return 0;
}

// 任何线程都可调用；队列满 = 已有一个待处理的唤醒 ⇒ 不是错误。
static void ffrdp_p2p_notify(P2P_LOWLEVEL *p)
{
    char b = 1;
    int  fd, n;

    if (!p) return;
    /* fd 由本层线程在退出时置 -1 并关闭 ⇒ 取 fd 与发送都要在 lock 里，否则可能写到已关闭的编号上
     * （stop()/start() 会让这条路径在运行期真的发生）。 */
    pthread_mutex_lock(&p->lock);
    fd = p->notify;
    if (fd >= 0) {
        // 结果存进变量而不是丢掉 —— send() 是 warn_unused_result。
        n = (int)send(fd, &b, 1, 0);
        (void)n;
    }
    pthread_mutex_unlock(&p->lock);
}

static void ffrdp_p2p_notify_drain(P2P_LOWLEVEL *p)
{
    char b[64];
    // 必须读空：留一个字节在队列里，select() 会一直报可读 ⇒ 整圈自旋。
    if (!p || p->notify < 0) return;
    while (recv(p->notify, b, sizeof(b), 0) > 0) { }
}

// asleep 与 deadline 同一把锁：先置 asleep 再读期限 ⇒ 期间的 timer() 看到 asleep=1 会发字节，
// 而那个字节已被缓冲 ⇒ 随后的 select() 立刻返回（唤醒不会丢）。
static uint32_t ffrdp_p2p_sleep_begin(P2P_LOWLEVEL *p)
{
    uint32_t d;
    pthread_mutex_lock(&p->lock);
    p->asleep = 1;
    d = p->deadline;
    pthread_mutex_unlock(&p->lock);
    return d;
}

static void ffrdp_p2p_sleep_end(P2P_LOWLEVEL *p)
{
    pthread_mutex_lock(&p->lock);
    p->asleep = 0;
    pthread_mutex_unlock(&p->lock);
}

// 到点就投递：期限在回调**之前**消费掉 ⇒ 回调里 arm 的下一个不被覆盖，不 arm 就停表。
static void ffrdp_p2p_tick(P2P_LOWLEVEL *p)
{
    uint32_t now = get_timestamp32_ms();
    pthread_mutex_lock(&p->lock);
    if (!p->deadline || ffrdp_ts_diff(p->deadline, now) > 0) {
        pthread_mutex_unlock(&p->lock);
        return;
    }
    p->deadline = 0;
    pthread_mutex_unlock(&p->lock);
    if (p->callback) p->callback(p->cbctx, FFRDP_LOWLEVEL_TYPE_TIMER, NULL, 0);
}

// 库的线程只能走到这里：拷进队列 + 叫醒。交付在 ffrdp_p2p_lowlevel_proc 里做。
static void ffrdp_p2p_enqueue(P2P_LOWLEVEL *p, int kind, const char *peer, int via_relay,
                              const uint8_t *data, int len)
{
    P2P_RX_SLOT *s;
    int          slot;

    if (!p || len < 0 || len > (int)sizeof(p->q[0].data) || (len > 0 && !data)) return;
    pthread_mutex_lock(&p->qlock);
    if (p->closing) { pthread_mutex_unlock(&p->qlock); return; }
    if (p->q_count >= P2P_RX_SLOTS) {
        p->rx_drop++;
        if (p->rx_drop <= 3 || (p->rx_drop % 500) == 0) {
            printf("<3> ffrdp: p2p 接收队列满，已丢 %u 个包（本层线程跟不上库的交付）\n", p->rx_drop);
            fflush(stdout);
        }
        pthread_mutex_unlock(&p->qlock);
        return;
    }
    slot = (p->q_head + p->q_count) % P2P_RX_SLOTS;
    p->q_count++;
    s            = &p->q[slot];
    s->kind      = kind;
    s->len       = len;
    s->via_relay = via_relay;
    s->peer[0]   = '\0';
    if (peer) snprintf(s->peer, sizeof(s->peer), "%s", peer);
    if (len > 0) memcpy(s->data, data, (size_t)len);
    pthread_mutex_unlock(&p->qlock);
    ffrdp_p2p_notify(p);
}

// 只有本层线程调用；返回 0 = 队列空。
static int ffrdp_p2p_dequeue(P2P_LOWLEVEL *p, P2P_RX_SLOT *out)
{
    int rc = 0;

    pthread_mutex_lock(&p->qlock);
    if (p->q_count > 0) {
        *out        = p->q[p->q_head];
        p->q_head   = (p->q_head + 1) % P2P_RX_SLOTS;
        p->q_count--;
        rc = 1;
    }
    pthread_mutex_unlock(&p->qlock);
    return rc;
}

// 库的事件（跑在库自己的 worker 线程上，不能阻塞、不能调回库的 send）。
static long ffrdp_p2p_event(void *cbctx, int type, void *buf, int len)
{
    P2P_LOWLEVEL *p = (P2P_LOWLEVEL*)cbctx;

    (void)len;
    if (!p) return -1;
    if (type == FFP2P_EVENT_CONNECTED) {
        const FFP2P_CONN_INFO *ci = (const FFP2P_CONN_INFO*)buf;

        if (!ci) return 0;
        // 中继腿也会报 CONNECTED（via_relay=1）—— 两条腿对协议层都是"可用"，区别只进日志。
        /* 但同一条连接会报两次：先中继腿通，打洞成功切 DUAL 再报一次（库把"腿可用"和
         * "路径升级"都算 CONNECTED）。LINK 对协议层的语义是"可以开始握手" ⇒ 重报等于把
         * 一条已建立的会话重新握手（实测 hs 回到 1、cwnd 掉到 1、10s 后 handshake timed out）。
         * 腿切换对协议层不可见（对端地址是合成的），所以按"断开 → 连上"的边沿报。 */
        if (p->link_up) {
            printf("<7> ffrdp: p2p 链路已在用，切腿不重报（对端 %s）\n", ci->addr);
            fflush(stdout);
            return 0;
        }
        p->link_up = 1;
        ffrdp_p2p_enqueue(p, P2P_MSG_LINK, ci->addr, ci->via_relay, NULL, 0);
    } else if (type == FFP2P_EVENT_DATA) {
        const FFP2P_RX_INFO *ri = (const FFP2P_RX_INFO*)buf;
        if (!ri || !ri->data || ri->len <= 0) return 0;
        ffrdp_p2p_enqueue(p, P2P_MSG_DATA, NULL, 0, ri->data, ri->len);
    } else if (type == FFP2P_EVENT_DISCONNECTED) {
        // 真的断了（两条腿都没了）⇒ 下次 CONNECTED 才是新的一轮，LINK 要重报。
        p->link_up = 0;
        printf("<3> ffrdp: p2p 链路断开（reason %d），协议层按 keepalive 判死\n", buf ? *(int*)buf : -1);
        fflush(stdout);
    }
    return 0;
}

static int ffrdp_p2p_lowlevel_send(void *fl, uint64_t addr, uint8_t *buf, int len)
{
    P2P_LOWLEVEL *p = (P2P_LOWLEVEL*)fl;
    int           rc;

    // addr 在这里没有意义：对端由库按 link 唯一确定（单 peer）。协议层照旧带着它，是因为
    // 接口对两个后端是同一个。
    (void)addr;
    if (!p || !buf || len <= 0) return -1;
    /* p2p 句柄在 stop()/start() 之间会被换掉 ⇒ 取用与调用要在 plock 里，否则会打到已 exit 的实例。 */
    pthread_mutex_lock(&p->plock);
    rc = p->p2p ? ffp2p_client_send(p->p2p, 0, buf, len) : -1;
    pthread_mutex_unlock(&p->plock);
    if (rc > 0) return 0;   // 库自己吞下了这一帧（成功时返回 len）
    // 没送出去只有两种原因：链路还没通（上层的握手/重传会再来），或载荷超了库的上限
    // （ffrdp.c 已经把 mss 钳住，真出现就是配置或两端不一致）。都要记账并限频打出来 ——
    // 静默返回 -1 会让"链路通了却一个字节都过不去"无从判断是没发还是没回。
    p->tx_fail++;
    p->tx_fail_last = rc;
    if (p->tx_fail <= 3 || (p->tx_fail % 500) == 0) {
        printf("<3> ffrdp: p2p send 没送出去（%d），累计 %u 帧；payload %d 字节\n",
               rc, p->tx_fail, len);
        fflush(stdout);
    }
    return -1;
}

// 一次 timer 请求（任何线程）。三类白唤醒在这里滤掉：调用方就是本线程、新期限不比已 arm 的早、
// 本线程没在睡。
static int ffrdp_p2p_lowlevel_timer(void *fl, uint32_t deadline_ms)
{
    P2P_LOWLEVEL *p = (P2P_LOWLEVEL*)fl;
    uint32_t      old;
    int           wake, from_loop;

    if (!p) return -1;
    pthread_mutex_lock(&p->lock);
    old         = p->deadline;
    p->deadline = deadline_ms;
    wake        = (old == 0) || ffrdp_ts_before(deadline_ms, old) || p->asleep;
    pthread_mutex_unlock(&p->lock);
    from_loop = (p->mthread.hthread && p->mthread.hthread == (void*)pthread_self());
    if (wake && !from_loop) ffrdp_p2p_notify(p);
    return 0;
}

// 拆掉"这一次连接"：关库回调入口、停并 join 本层线程、再关 ffp2p。对象本身留着，可以再 start()。
// **不能**从这个后端自己的回调里调它（那里 join 自己）。
static void ffrdp_p2p_link_release(P2P_LOWLEVEL *p)
{
    void *inst;

    // 先关门：库的回调从此不再入队（否则下面的 join/free 会和它抢队列）；顺手丢掉旧链路留下的事件，
    // 否则重新 start 后的第一圈会把上一轮的 LINK/DATA 当成本轮的。
    pthread_mutex_lock(&p->qlock);
    p->closing  = 1;
    p->q_head   = 0;
    p->q_count  = 0;
    pthread_mutex_unlock(&p->qlock);
    // 顺序就是要点：**先置停标志、再唤醒** —— 反过来的话，一个正在两圈之间的线程会吃掉字节、
    // 看不到标志、又睡回去。
    p->mthread.flags |= MOD_THREAD_FLAG_STOP;
    ffrdp_p2p_notify(p);
    module_thread_set_state(&p->mthread, 0);   // 停它并 join：线程拥有唤醒 socket
    // 线程已停 ⇒ 现在才能关 ffp2p（它的 worker 会回调本层，虽然已被 closing 挡住）。
    pthread_mutex_lock(&p->plock);
    inst = p->p2p;
    p->p2p = NULL;
    pthread_mutex_unlock(&p->plock);
    if (inst) {
        ffp2p_client_set(inst, FFP2P_KEY_STATE, (void*)(intptr_t)0);
        ffp2p_client_exit(inst);
    }
}

static void ffrdp_p2p_lowlevel_exit(void *fl)
{
    P2P_LOWLEVEL *p = (P2P_LOWLEVEL*)fl;
    if (!p) return;
    // 契约上 exit() 不能从自己的回调里调（那里 join 自己）；这一支只把停标志立起来，
    // 线程跑完这一圈自己退出（与 UDP 后端同一处理）。
    if (p->mthread.hthread && p->mthread.hthread == (void*)pthread_self()) {
        p->mthread.flags |= MOD_THREAD_FLAG_STOP;
        return;
    }
    ffrdp_p2p_link_release(p);
    pthread_mutex_destroy(&p->lock);
    pthread_mutex_destroy(&p->qlock);
    pthread_mutex_destroy(&p->plock);
    free(p->params);
    free(p);
}

static void* ffrdp_p2p_lowlevel_proc(void *arg)
{
    P2P_LOWLEVEL *p = (P2P_LOWLEVEL*)arg;
    P2P_RX_SLOT  *m = (P2P_RX_SLOT*)malloc(sizeof(P2P_RX_SLOT));

    if (!m) { printf("<2> ffrdp: p2p 低层线程没有内存\n"); return NULL; }
    thread_setname("ffrdp-p2p-lowlvl");
    socket_init();

    while (!module_thread_check_exit(&p->mthread)) {
        struct timeval tv, *tvp = NULL;
        uint32_t       dl;
        fd_set         rfds;
        int            ret;

        if (module_thread_check_pause(&p->mthread)) { usleep(100 * 1000); continue; }
        // 唤醒 socket 也由本线程建/关（与 socket_init()/socket_exit() 同一层）；建不出来就下一圈再试。
        if (p->notify < 0 && ffrdp_p2p_wakeup_create(p) != 0) {
            printf("<2> ffrdp: p2p 低层建不出唤醒 socket\n");
            usleep(100 * 1000); continue;
        }
        // 睡到有包 / 期限到 / 被叫醒；没有期限就永久睡（轮询只会白烧 CPU）。
        dl = ffrdp_p2p_sleep_begin(p);
        if (dl) {
            int32_t left = ffrdp_ts_diff(dl, get_timestamp32_ms());
            if (left < 0) left = 0;   // 已经到点：立刻回来
            tv.tv_sec  = left / 1000;
            tv.tv_usec = (left % 1000) * 1000;
            tvp = &tv;
        }
        FD_ZERO(&rfds);
        FD_SET(p->notify, &rfds);
        ret = select(p->notify + 1, &rfds, NULL, NULL, tvp);
        ffrdp_p2p_sleep_end(p);
        if (ret == -1) {
            if (socket_errno() == EINTR) continue;   // 信号不是错误，也不该导致睡回去
            printf("ffrdp: p2p select error !\n"); fflush(stdout);
            usleep(100 * 1000); continue;
        }
        if (ret > 0 && FD_ISSET(p->notify, &rfds)) ffrdp_p2p_notify_drain(p);

        // 把这一圈的货交付完（有上限：一圈最多一个队列的深度，保证 tick 不会被洪水饿死）。
        {   int n;

            for (n = 0; n < P2P_RX_SLOTS; n++) {
                if (!ffrdp_p2p_dequeue(p, m)) break;
                if (m->kind == P2P_MSG_LINK) {
                    // 日志归协议层：只有它知道自己是服务端还是客户端、要不要此刻发 SYN。
                    if (p->link_cb) p->link_cb(p->link_user, m->peer, m->via_relay);
                } else {
                    FFRDP_LOWLEVEL_MSG msg;

                    // 库交付的包不带来源地址：一律用那个固定值（见 lowlevel.h 的 ffrdp_p2p_peer_addr）。这样换腿、
                    // 换 NAT 端口对协议层完全不可见 —— 协议只认"同一对端"，路径归库管。
                    msg.addr = ffrdp_p2p_peer_addr();
                    msg.buf  = m->data;
                    msg.len  = m->len;
                    if (p->callback) p->callback(p->cbctx, FFRDP_LOWLEVEL_TYPE_RECV, &msg, sizeof(msg));
                }
            }
        }
        // 先收活、再取时钟 ⇒ 回调里 arm 的 tick 在同一圈投递（而不是下一圈）。
        ffrdp_p2p_tick(p);
    }

    {   int fd;
        pthread_mutex_lock(&p->lock);
        fd = p->notify;
        p->notify = -1;
        pthread_mutex_unlock(&p->lock);
        if (fd >= 0) closesocket(fd);
    }
    socket_exit();
    free(m);
    return NULL;
}

FFRDP_LOWLEVEL* ffrdp_p2p_lowlevel_init(const char *params, FFRDP_LOWLEVEL_CB callback, void *cbctx,
                                        FFRDP_P2P_LINK_CB link_cb, void *link_user)
{
    P2P_LOWLEVEL *p;

    if (!params || !params[0]) return NULL;
    p = (P2P_LOWLEVEL*)calloc(1, sizeof(P2P_LOWLEVEL));
    if (!p) return NULL;
    p->send      = ffrdp_p2p_lowlevel_send;
    p->timer     = ffrdp_p2p_lowlevel_timer;
    p->exit      = ffrdp_p2p_lowlevel_exit;
    p->callback  = callback;
    p->cbctx     = cbctx;
    p->link_cb   = link_cb;
    p->link_user = link_user;
    p->notify    = -1;
    p->mthread.proc = ffrdp_p2p_lowlevel_proc;
    p->mthread.arg  = p;
    pthread_mutex_init(&p->lock , NULL);
    pthread_mutex_init(&p->qlock, NULL);
    pthread_mutex_init(&p->plock, NULL);
    // params 由本层持有到 start()：库 init 要整串，而两段式意味着中间还要插一步"挂句柄"。
    {   size_t n    = strlen(params);
        char  *copy = (char*)malloc(n + 1);
        if (!copy) {
            pthread_mutex_destroy(&p->lock); pthread_mutex_destroy(&p->qlock);
            pthread_mutex_destroy(&p->plock); free(p);
            return NULL;
        }
        memcpy(copy, params, n + 1);
        p->params = copy;
    }
    return (FFRDP_LOWLEVEL*)p;
}

// 打日志用：把 dtoken/s_dtoken、relay_psk/s_relay_psk 的值换成 ***，其余原样。它们是设备身份
// 凭证与中继密钥，不能因为排障日志泄漏到 console / 日志文件。装不下就截断（只影响这一行日志）。
static void ffrdp_p2p_params_log(const char *params, char *out, size_t cap)
{
    const char *p = params;
    size_t      o = 0;

    while (*p && o + 1 < cap) {
        const char *end  = strchr(p, ',');
        size_t      n    = end ? (size_t)(end - p) : strlen(p);
        int         hide = (n >= 9 && memcmp(p, "s_dtoken:", 9) == 0) ||
                           (n >= 7 && memcmp(p, "dtoken:", 7) == 0) ||  // "dtoken:" 是 7 个字符
                           (n >= 12 && memcmp(p, "s_relay_psk:", 12) == 0) ||
                           (n >= 10 && memcmp(p, "relay_psk:", 10) == 0);  // 中继密钥同样不能进日志

        if (hide) {
            size_t k = (size_t)(strchr(p, ':') - p) + 1;  // 保留 "键名:"
            if (o + k + 3 < cap) { memcpy(out + o, p, k); o += k; memcpy(out + o, "***", 3); o += 3; }
        } else if (o + n < cap) {
            memcpy(out + o, p, n); o += n;
        }
        if (end && o + 1 < cap) out[o++] = ',';  // 只有还有下一段才补逗号（末段 end == NULL）
        p = end ? end + 1 : p + n;
    }
    out[o] = '\0';
}

int ffrdp_p2p_lowlevel_start(FFRDP_LOWLEVEL *fl)
{
    P2P_LOWLEVEL *p = (P2P_LOWLEVEL*)fl;
    char          params[768];
    char          token [128];
    char          shown [768];

    if (!p || p->p2p) return -1;
    if (p->mthread.hthread) ffrdp_p2p_link_release(p);  // 上一次 start 失败可能留下一个还在跑的线程
    pthread_mutex_lock(&p->plock);
    snprintf(token, sizeof(token), "%s", p->dtoken);
    pthread_mutex_unlock(&p->plock);
    if (!strstr(p->params, "server:")) { printf("ffrdp_init: p2p 必须给 server:<信令服务器>\n"); return -1; }
    /* local:<UUID> 可以不写：带 dtoken 时库自己发一次 vnet.sync 把 uuid 换回来（见
     * resolve_local_uuid_from_token）。两个都没给才一定建不了链，这里只提醒、不拦 ——
     * 调用方的正常流程是 init 之后先 set("dtoken")、再 set("i_state","1") 起链。 */
    if (!strstr(p->params, "local:") && !strstr(p->params, "dtoken:") && !token[0])
        printf("<2> ffrdp: p2p 既没给 local:<本机 UUID> 也没给 dtoken:<设备 token>，将无法建链\n");
    snprintf(params, sizeof(params), "%s", p->params);
    /* ffrdp_set("dtoken") 下发的凭证：**最后追加** ⇒ 与 params 里的同名键同时存在时以它为准。
     * 只在下一次 start 生效（set 本身不重启：init 后起链用 i_state 1，换凭证用 4 重启）。 */
    if (token[0]) {
        size_t n = strlen(params);
        if (n + sizeof(token) + 12 < sizeof(params)) snprintf(params + n, sizeof(params) - n, ",s_dtoken:%s", token);
    }
    /* 被动端（不配 remote）只能靠 sync 拿到链路与对端候选，而 ffp2p 默认 sync_idle = 30 s ⇒
     * 打洞要等半分钟，比协议层握手和应用层建连超时都长。只补"没显式给"的 10 s：再快就变成
     * 频繁打信令；用户写了 sync_idle 就完全听用户的。 */
    {   size_t n = strlen(params);
        if (!strstr(params, "sync_idle") && n + 24 < sizeof(params))
            snprintf(params + n, sizeof(params) - n, ",i_sync_idle:10000");
    }
    /* 稳定期上限：打洞刚通的十几秒里路径还在抖（两端 NAT 的映射/过滤没稳住），这时一接管就往
     * 对端灌满帧，实测"只过 20 B 的 HELLO、帧一个都过不去"。库按"攒够 N 个无丢包来回"退出
     * （默认 N=32、40 ms 一个探活，200 ms RTT 约 7.7 s），这个上限只用来兜底失败重打洞；
     * 成对配：N × (RTT + 探活间隔) 必须小于它，否则永远攒不够 ⇒ 一路判失败。
     * 只认 "i_stabilize:"（只配 i_stabilize_probes 时也要命中，两个键成对生效）。 */
    {   size_t n = strlen(params);
        if (!strstr(params, "i_stabilize:") && n + 26 < sizeof(params))
            snprintf(params + n, sizeof(params) - n, ",i_stabilize:15000");
    }
    /* 帧层加密**默认开**：库自己的缺省是 0（FFP2 明文帧），产品侧要"不给就加密"。
     * 只补"没显式给"的 1 —— 写了 i_p2p_crypto:0 就完全听用户的（但两端必须一致：一端开
     * 一端关，收侧按模式不符把整帧丢掉，现象照样是一个字节都过不去）。 */
    {   size_t n = strlen(params);
        if (!p2p_crypto_value(params) && n + 18 < sizeof(params))
            snprintf(params + n, sizeof(params) - n, ",i_p2p_crypto:1");
    }
    /* 中继参数**默认自动取**：本后端一条连接一个实例，不像 vpn 那样带 dtoken 的对端实例成堆，
     * 打开 relay_auto 只多一次 vnet.sync。给了凭证才补；调用方显式给了中继地址或
     * i_relay_auto 就完全听调用方的（显式地址优先，不需要再问控制面）。 */
    {   size_t n = strlen(params);

        if (strstr(params, "dtoken:") && !strstr(params, "relay:") &&
            !strstr(params, "relay_server") && !strstr(params, "i_relay_auto") &&
            n + 16 < sizeof(params))
            snprintf(params + n, sizeof(params) - n, ",i_relay_auto:1");
    }
    /* 中继腿**先通、直连后接管**：库缺省是"打洞连失 3 轮才兜底"，对交互式业务太晚，
     * 而中继腿本来就比首轮打洞快（实测 1 s 级）。没有中继地址时库不会开这条腿，
     * 这个键是无害的；调用方显式写 i_dual:0 就保持"失败才兜底"。 */
    {   size_t n = strlen(params);
        if (!strstr(params, "i_dual") && n + 12 < sizeof(params))
            snprintf(params + n, sizeof(params) - n, ",i_dual:1");
    }
    // 先起本层线程（唤醒 socket 与队列的另一端都在它手里），再建链 ⇒ 库的第一批事件就有人收。
    pthread_mutex_lock(&p->qlock);
    p->closing = 0;
    p->q_head  = 0;
    p->q_count = 0;
    pthread_mutex_unlock(&p->qlock);
    module_thread_set_state(&p->mthread, 1);
    p->p2p = ffp2p_client_init((void*)params, ffrdp_p2p_event, p);
    if (!p->p2p) {
        ffrdp_p2p_params_log(params, shown, sizeof(shown));
        printf("<2> ffrdp: ffp2p init 失败（params %s）\n", shown);
        ffrdp_p2p_link_release(p);
        pthread_mutex_lock(&p->qlock); p->closing = 0; pthread_mutex_unlock(&p->qlock);
        return -1;
    }
    if (ffp2p_client_set(p->p2p, FFP2P_KEY_STATE, (void*)(intptr_t)1) != 0) {
        ffrdp_p2p_params_log(params, shown, sizeof(shown));
        printf("<2> ffrdp: ffp2p 启动失败（params %s）\n", shown);
        ffrdp_p2p_link_release(p);
        pthread_mutex_lock(&p->qlock); p->closing = 0; pthread_mutex_unlock(&p->qlock);
        return -1;
    }
    ffrdp_p2p_params_log(params, shown, sizeof(shown));
    printf("<6> ffrdp: p2p 已启动（%s），帧层加密%s\n", shown,
           p2p_crypto_on(params) ? "开" : "关（i_p2p_crypto:0）");
    fflush(stdout);
    return 0;
}

int ffrdp_p2p_lowlevel_running(FFRDP_LOWLEVEL *fl)
{
    P2P_LOWLEVEL *p = (P2P_LOWLEVEL*)fl;
    int           on;
    if (!p) return 0;
    pthread_mutex_lock(&p->plock);
    on = p->p2p ? 1 : 0;
    pthread_mutex_unlock(&p->plock);
    return on;
}

int ffrdp_p2p_lowlevel_set_dtoken(FFRDP_LOWLEVEL *fl, const char *token)
{
    P2P_LOWLEVEL *p = (P2P_LOWLEVEL*)fl;
    if (!p) return -1;
    pthread_mutex_lock(&p->plock);
    snprintf(p->dtoken, sizeof(p->dtoken), "%s", token ? token : "");
    pthread_mutex_unlock(&p->plock);
    return 0;
}

// 拆链但**保留对象**：停并 join 本层线程、关掉 ffp2p，下一次 start() 重新建链。
int ffrdp_p2p_lowlevel_stop(FFRDP_LOWLEVEL *fl)
{
    P2P_LOWLEVEL *p = (P2P_LOWLEVEL*)fl;

    if (!p) return -1;
    if (p->mthread.hthread && p->mthread.hthread == (void*)pthread_self()) {
        p->mthread.flags |= MOD_THREAD_FLAG_STOP;
        return -1;
    }
    if (!p->mthread.hthread && !p->p2p) return 0;  // 已经停着
    ffrdp_p2p_link_release(p);
    // 复位"这一次连接"的状态：再 start 时从头来（LINK 要重报、失败计数不再累计）。
    pthread_mutex_lock(&p->qlock);
    p->closing = 0;
    pthread_mutex_unlock(&p->qlock);
    p->link_up      = 0;
    p->tx_fail      = 0;
    p->tx_fail_last = -1;
    pthread_mutex_lock(&p->lock);
    p->deadline = 0;
    p->asleep   = 0;
    pthread_mutex_unlock(&p->lock);
    printf("<6> ffrdp: p2p 后端已停止（等下一次 start）\n");
    fflush(stdout);
    return 0;
}

int ffrdp_p2p_mss_limit(const char *params)
{
    int payload = P2P_PAYLOAD_MAX;

    /* 帧层加密**默认开**（见 ffrdp_p2p_lowlevel_start）：应用侧上限收到 1384（FFP2 的头与
     * tag 占 16 字节），只有显式 i_p2p_crypto:0 才回到 1400。两处口径必须与 start 的注入
     * 完全一致：按明文放宽、实际却加密 ⇒ 每帧都超过库上限，send 恒 -1，一个字节都过不去。 */
    if (p2p_crypto_on(params)) payload = P2P_PAYLOAD_MAX_CRYPTO;
    return (payload - P2P_FRAME_RESERVE) & ~3;
}

uint64_t ffrdp_p2p_peer_addr(void)
{
    return ffrdp_addr_make(0x7F000001u, 1);   // 127.0.0.1:1 —— 只为"这是个合成地址"一眼可辨
}
