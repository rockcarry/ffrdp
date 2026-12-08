#ifndef __FFRDP_LOWLEVEL_H__
#define __FFRDP_LOWLEVEL_H__

#include <stdint.h>

// The largest frame this interface carries, in bytes. It belongs to the interface rather than to UDP: it is
// how much a backend can receive into one buffer, and therefore the ceiling the layer above must stay under
// when it hands a frame over -- a receive beyond it is truncated, silently, on purpose. A backend that can
// carry something else says so with its own value (a serial link would have a much smaller one), which is
// why the layer above should size its frames from this constant rather than from a number of its own: on
// UDP it is the Ethernet sized limit this project is built on, and FFRDP_MAX_MSS is 1500 - 8, leaving room
// for the UDP header on top.
// 可用 -DFFRDP_LOWLEVEL_FRAME_MAX=... 覆盖（嵌入式小 MTU / 内存紧的时候 ✓）：它是每槽载荷的源头，
// 缩它 = 两块环同比缩（1500 → 1000 ⇒ 每槽 1512/1544 → 1016/1040 ✓）。
#ifndef FFRDP_LOWLEVEL_FRAME_MAX
#define FFRDP_LOWLEVEL_FRAME_MAX 1500
#endif

// 这个端点给自己开的收发缓冲大小（字节）：按上面的一帧上限算 N 帧，再给每帧留 6 字节余地 —— 协议层
// 会在一帧外面套几字节（4 字节帧头 + 2 字节 FEC seq），这里不引用它的宏：那是协议的事，传输层只需要
// 一个"装得下一段时间里在途的帧"的数。它跟着实现走（UDP 用一个 socket 缓冲，别的后端可能完全没有）。
// 取值口径（**安全余量，不是吞吐旋钮** ✓）：N ≥ 协议的在途上限（= 通告窗 / 发送环槽数），否则
//   · 发送侧：一个窗口的突发填不满内核发送队列 ⇒ sendto 报 EWOULDBLOCK ⇒ 帧被"内核没收下"打回 cwnd ✗；
//   · 接收侧：工作线程来不及收时静默丢包 ⇒ 重传上升 ✗。
// 默认档（窗口/在途 64 帧 × 1512 B ≈ 97 KB）⇒ 64 够用 ✓；吞吐档（窗口/在途 128 帧 ≈ 194 KB）⇒ 给 128 ✓。
// 内核会把请求翻倍、再按 net.core.wmem_max / rmem_max 夹（本仓实测上限 208 KB：64 档请求 96 KB ⇒ 实给 ≈192 KB；
// 128 档请求 188 KB ⇒ 被夹到 208 KB ⇒ 两档实得只差 8%）。可 -DFFRDP_LOWLEVEL_BUFFER_SIZE=... 覆盖 ✓。
#ifndef FFRDP_LOWLEVEL_BUFFER_SIZE
#define FFRDP_LOWLEVEL_BUFFER_SIZE (64 * (FFRDP_LOWLEVEL_FRAME_MAX + 6))
#endif

enum {
    FFRDP_LOWLEVEL_TYPE_RECV  = 1,
    FFRDP_LOWLEVEL_TYPE_TIMER = 2,
};

typedef struct {
    uint64_t addr; // 32bit ip + 16bit port
    void    *buf;
    int      len;
} FFRDP_LOWLEVEL_MSG;

// A lowlevel is a transport endpoint that owns a thread: it sends frames, receives frames, and reports
// ticks. Those three are the whole of what the layer above needs (tx, rx, timer), and they are what lets
// it stop knowing about sockets. The thread is part of the concept rather than an implementation detail:
// it is what allows the protocol above to be driven by the transport instead of by the application's loop.
//
// The callback runs on that thread, one call at a time, never entered from inside another:
//  - FFRDP_LOWLEVEL_TYPE_RECV: buf is a FFRDP_LOWLEVEL_MSG and len is sizeof(FFRDP_LOWLEVEL_MSG). The
//    message's buf points at the lowlevel's own buffer and is valid only for the duration of this call, so
//    copy what has to be kept. Handing msg->addr back to send() is how a reply is addressed.
//    One call per frame, but one lap of the transport's own thread may deliver several of them back to back
//    before the next TIMER: a backend that drains what is ready (the UDP one does, up to a bound) lets the
//    layer above answer a whole burst with a single reply instead of one per frame. A timer armed from
//    inside a receive callback is delivered in that same lap, and that is what makes the batching work.
//  - FFRDP_LOWLEVEL_TYPE_TIMER: buf is NULL and len is 0. Work that came due is done here, and the
//    callback is expected to call timer() again before returning, to say when it wants the next one.
//  - send() and timer() may be called from inside the callback. exit() may not: it joins this thread, so
//    calling it from here is a self join. Do not block in the callback either -- it is the receive path.
typedef long (*FFRDP_LOWLEVEL_CB)(void *cbctx, int type, void *buf, int len);

typedef struct {
    // 0 = handed to the transport, -1 = this frame was not accepted. Either way the frame is gone as far as
    // this layer is concerned; retransmitting it is the protocol's job, not the transport's.
    int  (*send )(void *fl, uint64_t addr, uint8_t *buf, int len); // addr: 32bit ip + 16bit port
    // Ask to be called back (FFRDP_LOWLEVEL_TYPE_TIMER) no later than this absolute millisecond, on the
    // same clock the implementation reports time with (utils.h 的 get_timestamp32_ms). 0 = no deadline, sleep
    // until a frame arrives. A deadline that has already passed means now, which is how a caller hurries
    // the thread up. Each call replaces the previous deadline rather than adding to it.
    // Callable from any thread: the layer above uses it from the application's thread when it has just
    // queued a frame, so that the frame goes out immediately instead of at the deadline set earlier.
    int  (*timer)(void *fl, uint32_t deadline_ms);
    void (*exit )(void *fl);
    // Turn a peer's text form ("1.2.3.4:5678", the backend's own syntax) into an addr that send() accepts,
    // so a layer that was configured with a peer can speak first. An addr taken out of a receive message
    // can simply be echoed back, but a peer that has not spoken yet has to be named some other way, and
    // the layout of the value is private to the backend -- only send() and this call ever look inside it.
    // Returns 0 on success, -1 if the text is not a peer the backend can address.
    // 这里没有"文本 → addr"的槽位：那个转换没有后端差异（addr 的布局是两条层共同的约定，见
    // utils.h 的 ffrdp_addr_make / ffrdp_addr_parse_text），所以它不属于传输层的接口。
} FFRDP_LOWLEVEL;

// params:
//  - if NULL return NULL
//  - "bind:127.0.0.1:1234", indicate bind address and port
//  - "none": do not bind. A client endpoint wants this: the source port is then chosen by the kernel when
//    the first frame goes out, which is what this project did before the transport owned the socket.
// p2p 端点不用这里的任何一形：它由 lowlevel-p2p.c 另外实现（库托管数据面，不建 socket），
// 参数是 ffp2p 的 key:value 串，入口见本文件末尾的 ffrdp_p2p_*。
FFRDP_LOWLEVEL* ffrdp_udp_lowlevel_init(void *params, FFRDP_LOWLEVEL_CB callback, void *cbctx);

// ffrdp on ffp2p 的传输后端（**库托管数据面**）。它和 lowlevel-udp.c 实现同一个 FFRDP_LOWLEVEL
// 接口，但两者互不依赖：本后端不建 socket、不接管 fd —— 发送交给 ffp2p_client_send()，接收来自库
// 的 FFP2P_EVENT_DATA（打洞腿与中继腿对上层是同一份载荷，走哪条由库决定）。
// 只在 configure 找到 libffp2p 的构建里存在（Makefile.am 的 HAVE_FFP2P），所以声明也用同一个开关
// 挡着：没有 libffp2p 的构建看不见它们，也就不可能误用。
#if FFRDP_WITH_FFP2P

// 链路就绪回调：**跑在 p2p 后端自己的工作线程上**（与 RECV/TIMER 同一个线程，三者不会并发）。
// peer_text 是库报的对端 "ip:port"；via_relay=1 表示这条链路是**中继腿**上报的。
// 协议层只能在这一刻拿到对端地址 —— p2p 没有可配的地址，客户端的第一个 SYN 必须在这里发，
// 而且必须在**这个线程**上发：库的回调线程里再调回库的 send 是重入。
typedef void (*FFRDP_P2P_LINK_CB)(void *user, const char *peer_text, int via_relay);

// params：ffp2p 的 key:value 串（local:/remote:/server:/dtoken:/relay:/relay_psk:/dual:/...），
// 由 ffrdp.c 原样透传（ffrdp 不维护第二份词表）。
// 返回的句柄**还没有开始建链**：调用方先把句柄挂到自己的上下文上，再 start()。两段式的唯一原因
// 就是那个回调 —— 否则链路就绪可能早于句柄就位，协议层会在 NULL 低层上发 SYN。
// ffrdp 的 start 不在 init 里做：由 ffrdp_set("i_state","1")（或 "4"/"5" 重启）触发，
// 这样 dtoken 可以先 set 再起链。
FFRDP_LOWLEVEL *ffrdp_p2p_lowlevel_init(const char *params, FFRDP_LOWLEVEL_CB callback, void *cbctx,
                                        FFRDP_P2P_LINK_CB link_cb, void *link_user);
int             ffrdp_p2p_lowlevel_start(FFRDP_LOWLEVEL *fl);

// 运行期控制（i_state 重启用）：
//  · set_dtoken：记下 ffrdp_set("dtoken") 下发的设备凭证，**下一次 start() 才用**（不自动重启）。
//    传空串/NULL = 清掉；设了就以它为准，覆盖 params 里的 s_dtoken:。
//  · stop：拆链并 join 本层线程、关掉库实例，但**保留对象**，可以再 start()。
//    对没启动过的句柄返回 0。不能在它自己的回调里调（那里 join 自己）。
//  · running：1 = 已建链（start 成功且尚未 stop）。
int             ffrdp_p2p_lowlevel_set_dtoken(FFRDP_LOWLEVEL *fl, const char *token);
int             ffrdp_p2p_lowlevel_stop(FFRDP_LOWLEVEL *fl);
int             ffrdp_p2p_lowlevel_running(FFRDP_LOWLEVEL *fl);

// p2p 端点只有一个对端，而库交付的包**没有来源地址** —— 协议层却要一个来标识"这条连接是谁"
// （服务端就是从它建立连接的）。所以两个方向共用这个固定值：它不是路由信息，真实地址由 libffp2p
// 维护（打洞/中继、NAT 换端口都在库里面）。取 127.0.0.1:1 是为了在 dump 里一眼认出"这是 p2p 的
// 合成地址"，而不是某个真的对端；真实对端地址看链路就绪那行日志。
uint64_t        ffrdp_p2p_peer_addr(void);

// 一个 ffrdp 帧（4 字节帧头 + mss [+ 2 字节 FEC 尾]）最多能有多大。
// libffp2p 的业务载荷上限比以太网 MTU 小（明文 1400、帧层加密 1384），超了 ffp2p_client_send 只会
// 返回 -1 —— 现场现象是"链路通了、一个字节都过不去"（协议侧只看到重传）⇒ 调用方必须用这个值把
// mss 钳住，而不是等它失败。
int ffrdp_p2p_mss_limit(const char *params);

#endif

#endif

