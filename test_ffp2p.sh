#!/usr/bin/env bash
# test_ffp2p.sh —— ffrdp over ffp2p（ffrdponffp2p://，@ 前是对端 uuid）一键测试
#
#   用法:
#     ./test_ffp2p.sh <二进制>                  # 同机双进程（最省事的冒烟，2 分钟出结论）
#     ./test_ffp2p.sh <二进制> user@host [密码] # 跨机：本地客户端 + 远端服务端（ssh 自动起停）
#     MODE=server ./test_ffp2p.sh <二进制>      # 只跑服务端（跨机时另一台跑 MODE=client）
#     MODE=client ./test_ffp2p.sh <二进制>      # 只跑客户端
#
#   第 4 个参数 / DUR：跑多少秒（默认 60）
#
#   环境变量:
#     LOCAL_UUID=ffrdp-p2p-cli  本端 uuid。**必须是固定的、且最好已经在服务端注册过**：
#                               每换一个新 uuid 服务端就多一台设备，打满 FFP2P_MAX_DEV_PER_USER(=10)
#                               之后 sync 直接回 1005（现象：一条 link 都发现不了，日志全是
#                               "sync failed: 1005"）。首次用新 uuid 前先在管理页 device.add 建好，
#                               或者直接沿用已经跑过的老 uuid。
#     LOCAL_DTOKEN=<设备 token> 该 uuid 在 device.add 时拿到的凭证，客户端用它做 dtoken；
#     PEER_DTOKEN=<设备 token>  服务端用自己那台设备的 token。**不给会 sync failed: 1002**
#                               （这一版信令对 sync 强制设备身份）。取法见下。
#     PEER_UUID=ffrdp-p2p-srv   对端 uuid（服务端模式=本端 uuid，客户端模式=remote），同样要已存在
#     SIGNAL=ffp2p.nat100.top   信令服务器（不写 scheme 默认 https；本机明文测试写 http://host:port）
#     MSS=1200                  给 URL 追加 mss（p2p 走 srflx 时整帧 1500 容易分片）；MSS= 空串则不追加
#     STUN=...                  显式 stun（默认由服务器下发）
#     DEBUG=1                   追加 i_debug:1（ffp2p 逐轮日志，排障用）
#     CONNECT_TIMEOUT=60        多少秒还没 established 就判失败、提前收工
#     LOGDIR=./logs
#     DRY=1                     只打印将执行的命令
#
#   为什么全程 stdbuf -oL -eL：test_ffrdp 的 stdout 一旦是文件/管道就是全缓冲，Ctrl+C 时
#   未刷出的部分全丢 —— 之前那份"只有 906 字节、停在 link discovered"的服务端日志就是这么来的。
#
#   判定（与 docs 对齐，避免再看错）:
#     sync failed: 1004 → 对端设备未注册（先在服务端 device.add <PEER_UUID>）
#     sync failed: 1005 → 配额打满（设备数 / link_total；清理测试设备或换 max_link）
#     sync failed: 1007 → 对端 offline（另一个进程没起 / 被 90s sweep）
#     有 punch round 但没有"链路就绪" → 打洞没成（NAT/防火墙，或对端 ffp2p 未启动）
#     有"链路就绪"但没有 established  → fd 交接过来了但数据面不通（MTU/丢包/对端未 attach）
#
#   dtoken 从哪来（自建信令最快，device.add 返回的 token 就是它）：
#     cd ~/ffp2p && ./ffp2p-server --http_port=18090 --database=/tmp/ffp2p-test.db --www=./www --admin=admin:admin &
#     API=http://127.0.0.1:18090/p2p.cgi  # 下面用 python3 取 token，避免装 jq
#     TOK=$(curl -s -X POST -H 'Content-Type: application/json' -d '{"name":"admin","passwd":"admin"}' "$API?action=login" | python3 -c 'import sys,json;print(json.load(sys.stdin)["data"]["token"])')
#     LOCAL_DTOKEN=$(curl -s -X POST -H 'Content-Type: application/json' -d '{"uuid":"ffrdp-p2p-cli","name":"cli"}' "$API?action=device.add&token=$TOK" | python3 -c 'import sys,json;print(json.load(sys.stdin)["data"]["token"])')
#     PEER_DTOKEN=$(curl -s -X POST -H 'Content-Type: application/json' -d '{"uuid":"ffrdp-p2p-srv","name":"srv"}' "$API?action=device.add&token=$TOK" | python3 -c 'import sys,json;print(json.load(sys.stdin)["data"]["token"])')
#     SIGNAL=http://127.0.0.1:18090 LOCAL_DTOKEN=$LOCAL_DTOKEN PEER_DTOKEN=$PEER_DTOKEN ./test_ffp2p.sh ./test_ffrdp
#       （自建 ffp2p-server 是明文 http，scheme 必须显式写；不写会被当成 https）
#
#   退出码: 0 = established 过；1 = 没通；2 = 参数/环境问题
set -u

BIN="${1:-}"; TARGET="${2:-}"; PASS="${3:-}"; DUR="${4:-${DUR:-60}}"
MODE="${MODE:-}"
LOGDIR="${LOGDIR:-$PWD/logs}"
STAMP="${STAMP:-$(date +%m%d-%H%M%S)}"
LOCAL_UUID="${LOCAL_UUID:-ffrdp-p2p-cli}"
PEER_UUID="${PEER_UUID:-ffrdp-p2p-srv}"
LOCAL_DTOKEN="${LOCAL_DTOKEN:-}"
PEER_DTOKEN="${PEER_DTOKEN:-}"
SIGNAL="${SIGNAL:-ffp2p.nat100.top}"
MSS="${MSS-1200}"
STUN="${STUN:-}"
DEBUG="${DEBUG:-0}"
CONNECT_TIMEOUT="${CONNECT_TIMEOUT:-60}"
DRY="${DRY:-0}"

usage() { awk 'NR > 1 { if ($0 !~ /^#/) exit; sub(/^# ?/, ""); print }' "$0"; exit 2; }
say()   { printf '%s  %s\n' "$(date +%H:%M:%S)" "$*"; }

[ -n "$BIN" ] || usage
[ -f "$BIN" ] || { echo "✗ 找不到文件: $BIN"; exit 2; }
case "$BIN" in /*) ;; *) BIN="$(cd "$(dirname -- "$BIN")" && pwd)/$(basename -- "$BIN")" ;; esac
[ -x "$BIN" ] || { echo "✗ 没有可执行权限: $BIN"; exit 2; }
case "$DUR" in ''|*[!0-9]*) echo "✗ DUR 必须是整数秒: $DUR"; exit 2 ;; esac
case "$CONNECT_TIMEOUT" in ''|*[!0-9]*) echo "✗ CONNECT_TIMEOUT 必须是整数秒"; exit 2 ;; esac
[ "$LOCAL_UUID" = "$PEER_UUID" ] && { echo "✗ LOCAL_UUID 与 PEER_UUID 不能相同"; exit 2; }
[ -n "$MODE" ] || { [ -n "$TARGET" ] && MODE=remote || MODE=local; }
case "$MODE" in local|remote|server|client) ;; *) echo "✗ MODE 只能是 local|remote|server|client"; exit 2 ;; esac
mkdir -p "$LOGDIR"

# ── URL ───────────────────────────────────────────────────────────────────────
# 角色由 authority 里的 @ 决定：服务端没有 @；客户端在 @ 前写**对端** uuid。
# local:<本机 uuid> 仍作为逗号键透传（给了 dtoken 时库也能自己反查，这里显式给更省一次 sync）。
url_of() {
    local u dt
    if [ "$1" = server ]; then
        u="ffrdponffp2p://${SIGNAL},local:${PEER_UUID}"
        dt="${PEER_DTOKEN:-}"
    else
        u="ffrdponffp2p://${PEER_UUID}@${SIGNAL},local:${LOCAL_UUID}"
        dt="${LOCAL_DTOKEN:-}"
    fi
    # dtoken 是设备身份凭证：**不带它 sync 会回 1002 unauthorized**（这一版信令强制）。
    # 从管理口 device.add 拿：curl … '?action=device.add&token=<管理员 token>'.
    # 产品代码应把 dtoken 留在 URL 外（ffrdp_set("dtoken", tok) + set("i_state","1") 起链）；
    # 这里是测试脚本，写进 URL 只为省一个命令行参数（库原样透传，不做特殊处理）。
    [ -n "$dt" ] && u="${u},dtoken:${dt}"
    [ -n "$MSS" ]     && u="${u},mss:${MSS}"
    [ -n "$STUN" ]    && u="${u},stun:${STUN}"
    [ "$DEBUG" = 1 ]  && u="${u},i_debug:1"
    # NATCHECK=1：启动时自检本端 NAT 映射行为（EIM / APDM）。APDM(对称/CGNAT) 下
    # srflx 互打只能单向通 —— 现象正是"打洞成功、握手偶尔过、数据几乎不过"。
    [ "${NATCHECK:-0}" = 1 ] && u="${u},i_nat_check:1"
    # EXTRA：原样追加到 URL 末尾（自带前导逗号），用来透传 ffp2p 自己的键而不改脚本，
    # 例如 EXTRA=",i_keep_alive:2000,i_rebuild_ms:0"。
    [ -n "${EXTRA:-}" ] && u="${u}${EXTRA}"
    printf '%s\n' "$u"
}

# ── 日志探测：把"卡在哪一步"变成一句人话 ──────────────────────────────────────
probe_stage() {   # $1 = 日志路径
    local f="$1"
    [ -s "$f" ] || { echo "启动"; return; }
    grep -aq 'sync failed: 1004' "$f" && { echo "err:1004 对端设备未注册"; return; }
    grep -aq 'sync failed: 1002' "$f" && { echo "err:1002 缺 dtoken/凭证无效"; return; }
    grep -aq 'sync failed: 1005' "$f" && { echo "err:1005 配额打满"; return; }
    grep -aq 'sync failed: 1007' "$f" && { echo "err:1007 对端 offline"; return; }
    grep -aq 'established'       "$f" && { echo "established（数据面通了）"; return; }
    grep -aq '链路就绪'          "$f" && { echo "已交接 fd（等握手）"; return; }
    grep -aq 'punch round'       "$f" && { echo "打洞中"; return; }
    grep -aq 'discovered'        "$f" && { echo "已发现链路"; return; }
    echo "启动"
}

# 等到 established；阶段变化才打印，避免刷屏。$1=日志 $2=标签 $3=秒数
wait_connect() {
    local f="$1" tag="$2" limit="$3" last="" st i=0
    while [ "$i" -lt "$limit" ]; do
        st="$(probe_stage "$f")"
        if [ "$st" != "$last" ]; then say "$tag: $st"; last="$st"; fi
        case "$st" in
            err:*)        return 1 ;;
            established*) return 0 ;;
        esac
        sleep 1; i=$((i+1))
    done
    say "$tag: ${limit}s 内没到 established（最后状态：$last）"
    return 1
}

# 在后台拉一个端点。$1=角色 $2=日志 $3=活多久（秒）⇒ 结果放 SPAWN_PID
# 用全局变量而不是 echo：`$(spawn ...)` 是子 shell，拿到的 pid 不在当前 shell 的子进程表里，
# 后面 `wait $pid` 会报 "not a child of this shell"，脚本直接跑飞（摘要时日志还没写完）。
SPAWN_PID=""
spawn() {
    local role="$1" log="$2" alive="$3" url
    url="$(url_of "$role")"
    if [ "$DRY" = 1 ]; then
        printf '  (DRY) ( sleep %s; echo quit ) | stdbuf -oL %s --%s=%s > %s\n' "$alive" "$BIN" "$role" "$url" "$log" >&2
        sleep "$alive" &
        SPAWN_PID=$!
        return
    fi
    # `echo quit` 不能省：只关掉 stdin（EOF）时 test_ffrdp 不一定会退出，脚本就会一直等下去
    # （实测：DUR=20 的那轮，established 都打出来了，进程还挂在那里）。timeout 再兜一层。
    ( sleep "$alive"; echo quit ) | timeout "$((alive + 10))" \
        stdbuf -oL -eL "$BIN" "--${role}=${url}" > "$log" 2>&1 &
    SPAWN_PID=$!
}

# ── 摘要 ──────────────────────────────────────────────────────────────────────
# 从 dump 里抽一行数字；没有就返回 "-"
pick() { grep -aoE "$2" "$1" 2>/dev/null | tail -1 | sed 's/.*: *//' | tr -d '\r' || true; }

summarize() {   # $1 = 日志 $2 = 标签
    local f="$1" tag="$2" nctx lost punch attach tr
    printf '── %s ── (%s, %s B)\n' "$tag" "$f" "$(wc -c < "$f" 2>/dev/null || echo 0)"
    if [ ! -s "$f" ]; then printf '   ✗ 日志是空的\n'; return 1; fi
    punch="$(grep -am1 'punch round' "$f" | grep -aoE 'punch round [0-9]+ in [0-9]+ms' || true)"
    attach="$(grep -am1 '链路就绪' "$f" | sed 's/^.*对端 */对端 /;s/[（(].*//;s/，.*//' || true)"
    nctx="$(grep -ac 'ffrdp_init: ' "$f" || true)"
    lost="$(grep -ac 'lost !' "$f" || true)"
    tr="$(grep -a '^total_send, total_recv:' "$f" | tail -1 | sed 's/^[^:]*: *//' || true)"
    printf '   %-8s %s\n' "打洞"   "${punch:-—}"
    printf '   %-8s %s\n' "fd交接" "${attach:-—}"
    printf '   %-8s established 命中 %s 次\n' "建连"  "$(grep -ac 'established' "$f" || true)"
    printf '   %-8s %s 次上下文（重建 %s 次） / lost %s 次\n' "上下文" "${nctx:-0}" "$(( ${nctx:-1} - 1 ))" "${lost:-0}"
    printf '   %-8s %s\n' "收发"   "${tr:-—}"
    if grep -aq 'conn [0-9]* .*handshake failed' "$f"; then
        printf '   %-8s 有握手失败（dump 里 "handshake failed"）\n' "⚠"
    fi
    [ "${nctx:-0}" -gt 1 ] && printf '   %-8s 重建过 %s 次：p2p 建链慢于应用层判死时会这样，先看上面的"打洞/fd交接"\n' "⚠" "$((nctx-1))"
    return 0
}

hint() {   # 根据日志给出下一步建议
    local f="$1"
    if grep -aq 'sync failed: 1004' "$f"; then
        echo "   → 对端设备没注册：在服务端 device.add ${PEER_UUID}（或用已存在的 uuid）"
    elif grep -aq 'sync failed: 1002' "$f"; then
        echo "   → 缺设备凭证：这个 uuid 要在信令上 device.add，把返回的 token 用 dtoken 带进 URL"
        echo "     （脚本里就是 LOCAL_DTOKEN / PEER_DTOKEN；逐端各自的 token，不能共用）"
    elif grep -aq 'sync failed: 1005' "$f"; then
        echo "   → 配额满（设备数 > FFP2P_MAX_DEV_PER_USER=10，或 link_total 打满）。"
        echo "     最快：改用**已经注册过**的 uuid 重跑（不会新建设备）："
        echo "       LOCAL_UUID=<已有uuid> PEER_UUID=<已有uuid> $0 $BIN …"
        echo "     或者登录管理页 device.list 找到测试设备逐个 device.del"
        echo "     （注意：每换一个新 uuid = 服务端多一台设备，${LOCAL_UUID} / ${PEER_UUID} 可能就是新设备）"
    elif grep -aq 'sync failed: 1007' "$f"; then
        echo "   → 对端 offline：另一端的进程没起，或被 90s 无 sync 的 sweep 清掉了"
    elif grep -aq 'punch round' "$f" && ! grep -aq '链路就绪' "$f"; then
        echo "   → 打洞没成：两端 NAT/防火墙，或对端 ffp2p 没起来；加 DEBUG=1 看 punch 逐轮日志"
    elif grep -aq '链路就绪' "$f" && ! grep -aq 'established' "$f"; then
        echo "   → fd 交接了但握手不过：优先怀疑数据面丢包。试 MSS=1200（排分片），"
        echo "     并确认对端日志里也有「链路就绪」（对端没 attach 会把收到的帧当非 FFP2 包丢掉）"
    fi
}

# ── 单端模式 ──────────────────────────────────────────────────────────────────
run_single() {   # $1 = server|client
    local role="$1" log="$LOGDIR/${STAMP}_p2p_${1}.log" pid
    local other; [ "$role" = server ] && other=client || other=server
    say "单端模式：本机跑 ${role}，${DUR}s 后自动退出"
    echo "   URL: $(url_of "$role")"
    echo "   另一端请这样跑："
    if [ "$role" = server ]; then
        echo "     MODE=client LOCAL_UUID=${LOCAL_UUID} PEER_UUID=${PEER_UUID} ./$(basename "$0") $(basename "$BIN")"
    else
        echo "     MODE=server LOCAL_UUID=${PEER_UUID} PEER_UUID=${LOCAL_UUID} ./$(basename "$0") $(basename "$BIN")"
    fi
    echo "   日志: $log"
    spawn "$role" "$log" "$DUR"; pid="$SPAWN_PID"
    wait_connect "$log" "$role" "$CONNECT_TIMEOUT" || true
    say "跑满 ${DUR}s 收工"
    wait "$pid" 2>/dev/null || true
    printf '\n'; summarize "$log" "$role"
    grep -aq 'established' "$log" && { echo "✅ $role 建立过连接"; exit 0; }
    echo "✗ $role 没建立连接"; hint "$log"; exit 1
}

# ── 本机双进程 ────────────────────────────────────────────────────────────────
run_local() {
    local slog="$LOGDIR/${STAMP}_p2p_server.log" clog="$LOGDIR/${STAMP}_p2p_client.log"
    local spid cpid ok=0
    say "同机双进程：服务端先起，3s 后起客户端（各跑 ${DUR}s）"
    echo "   server: $(url_of server)"
    echo "   client: $(url_of client)"
    echo "   日志  : $clog / $slog"
    spawn server "$slog" "$((DUR + 12))"; spid="$SPAWN_PID"
    sleep 3
    spawn client "$clog" "$DUR"; cpid="$SPAWN_PID"
    wait_connect "$clog" client "$CONNECT_TIMEOUT" && ok=1
    if [ "$ok" = 1 ]; then wait_connect "$slog" server 15 >/dev/null 2>&1 || true; fi
    wait "$cpid" 2>/dev/null || true
    kill "$spid" 2>/dev/null || true; wait "$spid" 2>/dev/null || true
    printf '\n'
    summarize "$clog" client
    printf '\n'
    summarize "$slog" server
    printf '\n'
    if [ "$ok" = 1 ]; then echo "✅ 通了（客户端 established）"; exit 0; fi
    echo "✗ 没通"; hint "$clog"
    exit 1
}

# ── 跨机（ssh）────────────────────────────────────────────────────────────────
run_remote() {
    local host="${TARGET#*@}" rbin="/tmp/$(basename "$BIN")_p2p"
    local slog="$LOGDIR/${STAMP}_p2p_server.log" clog="$LOGDIR/${STAMP}_p2p_client.log"
    local rslog="/tmp/${STAMP}_p2p_server.log" SSH SCP ok=0 cpid
    if command -v sshpass >/dev/null 2>&1 && [ -n "$PASS" ]; then
        SSH=(sshpass -p "$PASS" ssh -o ConnectTimeout=8 -o StrictHostKeyChecking=accept-new)
        SCP=(sshpass -p "$PASS" scp -o ConnectTimeout=8 -o StrictHostKeyChecking=accept-new)
    else
        SSH=(ssh -o ConnectTimeout=8 -o StrictHostKeyChecking=accept-new)
        SCP=(scp -o ConnectTimeout=8 -o StrictHostKeyChecking=accept-new)
    fi
    say "跨机：远端 $TARGET 做服务端，本机做客户端（各 ${DUR}s）"
    echo "   server: $(url_of server)   @ $TARGET"
    echo "   client: $(url_of client)   @ 本机"
    if [ "$DRY" != 1 ]; then
        say "上传二进制 → $rbin"
        "${SCP[@]}" -q "$BIN" "$TARGET:$rbin" || { echo "✗ scp 失败"; exit 3; }
        "${SSH[@]}" "$TARGET" "chmod +x '$rbin'" || { echo "✗ chmod 失败"; exit 3; }
        say "远端拉起服务端（日志 $rslog）"
        "${SSH[@]}" "$TARGET" "pkill -f '[/]${rbin#/} --server' 2>/dev/null; rm -f '$rslog'; ( sleep $((DUR + 12)) ) | stdbuf -oL -eL '$rbin' --server='$(url_of server)' > '$rslog' 2>&1" >/dev/null 2>&1 &
        sleep 4
    fi
    spawn client "$clog" "$DUR"; cpid="$SPAWN_PID"
    wait_connect "$clog" client "$CONNECT_TIMEOUT" && ok=1
    wait "$cpid" 2>/dev/null || true
    say "等服务端收尾"
    sleep 3
    if [ "$DRY" != 1 ]; then
        "${SCP[@]}" -q "$TARGET:$rslog" "$slog" 2>/dev/null || echo "⚠ 取回服务端日志失败（$rslog）"
        "${SSH[@]}" "$TARGET" "pkill -f '[/]${rbin#/} --server' 2>/dev/null" >/dev/null 2>&1 || true
    fi
    printf '\n'
    summarize "$clog" client
    printf '\n'
    summarize "$slog" server
    printf '\n'
    if [ "$ok" = 1 ]; then echo "✅ 通了（客户端 established）"; exit 0; fi
    echo "✗ 没通"; hint "$clog"
    exit 1
}

# ── 入口 ──────────────────────────────────────────────────────────────────────
echo "──────────────────────────────────────────────────────────"
echo " 二进制 : $BIN"
echo " 模式   : $MODE    时长 ${DUR}s   连不上就判失败 ${CONNECT_TIMEOUT}s"
echo " uuid   : 本端 ${LOCAL_UUID} / 对端 ${PEER_UUID}"
echo " 信令   : $SIGNAL    MSS ${MSS:-（不追加）}$([ "$DEBUG" = 1 ] && echo '    DEBUG on')"
echo " 日志   : $LOGDIR"
echo "──────────────────────────────────────────────────────────"

case "$MODE" in
    server|client) run_single "$MODE" ;;
    local)         run_local ;;
    remote)        run_remote ;;
esac
