// weir の層。socket は rt/weir_rt.h の UDP を使い、weir_rt_server_pump と weir_rt_client_pump で動かす(weir の README.md が最初に見るよう勧める tests/soak_rt.c の使い方)。
// LT は WEIR_UNRELIABLE_SEQUENCED(tests/soak_rt.c が状態の更新を送る方法)で lane 0、MD は WEIR_RELIABLE_ORDERED で lane 1 に載せる。
// 設定は weir_server_config_default と weir_client_config_default のままにし、接続数(max_clients)と使う lane の数(lane_count)に合わせた大きさだけ指定する。
// 接続トークンはバックエンドが作るものだが、ここにはバックエンドがないので、tests/soak_rt.c と同じく client が server と共有する鍵で自分で書く。
//
// WEIR_SLOT を定義すると、LT をすべて slot 1 で送る(ffi/weir.h の weir_msg の slot、docs/non-goals.md の最初の節)。
// LT は最新の値が届けばよいので、まだ送っていない古い LT は新しい LT で置き換えてよい。
//
// WEIR_BUDGET を定義すると、LT を送る前に weir_budget_get で今送ってよい量を聞き、足りなければその LT を送らない(ffi/weir.h の weir_budget_get の説明、docs/non-goals.md の最初の節)。
// weir は送る量を自分では抑えず、アプリがこの量を守ることを前提にしている。
// LT は最新の値が届けばよいので、今送れない LT は溜めずに飛ばしてよい。
// MD は必ず届ける通信なので、この量に関係なく送る。
#include "bk_sut.h"

#include "weir_rt.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <unistd.h>

#define LANE_LT 0
#define LANE_MD 1
#define LANES 2
#if defined(WEIR_SLOT)
#define NAME "weir-slot"
#define LT_SLOT 1
#define LT_ASKS_BUDGET false
#define LT_PRIMITIVE "WEIR_UNRELIABLE_SEQUENCED (lane 0, slot 1)"
#define LT_TUNING                                                         \
  ",{\"knob\":\"max_slots\",\"value\":\"1 (every LT is sent with slot 1)\"," \
  "\"reason\":\"only the latest LT value matters, so a newer LT replaces "  \
  "one that has not left yet\","                                          \
  "\"upstream_ref\":\"ffi/weir.h, docs/non-goals.md\"}"
#elif defined(WEIR_BUDGET)
#define NAME "weir-budget"
#define LT_SLOT 0
#define LT_ASKS_BUDGET true
#define LT_PRIMITIVE "WEIR_UNRELIABLE_SEQUENCED (lane 0)"
#define LT_TUNING                                                           \
  ",{\"knob\":\"weir_budget_get\",\"value\":\"asked before every LT; an "    \
  "LT that the budget does not cover is not sent\","                         \
  "\"reason\":\"only the latest LT value matters, so an LT that cannot go "  \
  "now is skipped instead of queued\","                                      \
  "\"upstream_ref\":\"ffi/weir.h, docs/non-goals.md\"}"
#else
#define NAME "weir"
#define LT_SLOT 0
#define LT_ASKS_BUDGET false
#define LT_PRIMITIVE "WEIR_UNRELIABLE_SEQUENCED (lane 0)"
#define LT_TUNING ""
#endif

// unreliable のメッセージは 1 つの datagram に入る長さまで送れる(proto/conn.c の chunk_limit)。
// 既定の mtu 1200 から、header_max(先頭 1 + 接続 ID + packet 番号 4)、WEIR_ACK_RESERVE 128、WEIR_MSG_OVERHEAD_MAX 21、WEIR_TAG 16 を引く。
// 接続 ID は client から server への datagram にだけ付くので、短い方になるその向きの値にする。
#define MAX_PAYLOAD (1200 - (1 + WEIR_CID_MAX + 4) - 128 - 21 - 16)

#define TOKEN_LIFETIME_S 60
#define EVENT_BATCH 64

static const uint8_t SERVER_KEY[32] = {11, 22, 33};

typedef struct {
  weir_rt *rt;
  void *client_mem;
  weir_client *client;
  bool connect_reported;
  bool disconnect_reported;
} client_conn;

typedef struct {
  bk_sut *sut;
  int epoll;
  weir_rt *server_rt;
  void *server_mem;
  weir_server *server;
  client_conn *clients;
  int n_clients;
  uint8_t server_addr[WEIR_ADDR_MAX];
  size_t server_addr_len;
} bench_t;

static size_t make_addr(uint8_t *out, const char *host, uint16_t port) {
  char text[64];
  snprintf(text, sizeof(text), "%s:%u", host, port);
  return weir_rt_addr_parse(text, out, WEIR_ADDR_MAX);
}

static weir_rt *open_udp(const bench_t *b, uint16_t port) {
  weir_rt_udp_config cfg;
  weir_rt_udp_config_default(&cfg);
  cfg.bind_len = (uint8_t)make_addr(cfg.bind_addr, "0.0.0.0", port);
  weir_rt *rt = weir_rt_udp_open(&cfg);
  struct epoll_event ev = {.events = EPOLLIN};
  if (rt != NULL &&
      epoll_ctl(b->epoll, EPOLL_CTL_ADD, weir_rt_fd(rt), &ev) != 0) {
    weir_rt_close(rt);
    return NULL;
  }
  return rt;
}

// lane_count は server と client で同じでなければならない(ffi/weir.h の weir_config)
static void set_sizes(weir_config *cfg) {
  cfg->lane_count = LANES;
  cfg->max_slots = LT_SLOT;
}

static void bench_close(void *t) {
  bench_t *b = t;
  for (int i = 0; b->clients != NULL && i < b->n_clients; ++i) {
    weir_rt_close(b->clients[i].rt);
    free(b->clients[i].client_mem);
  }
  free(b->clients);
  weir_rt_close(b->server_rt);
  free(b->server_mem);
  if (b->epoll >= 0) {
    close(b->epoll);
  }
  free(b);
}

static bench_t *create(bk_sut *sut) {
  bench_t *b = calloc(1, sizeof(*b));
  if (b == NULL) {
    return NULL;
  }
  b->sut = sut;
  b->epoll = epoll_create1(EPOLL_CLOEXEC);
  return b;
}

static void *bench_listen(bk_sut *sut, uint16_t port, int max_conns) {
  bench_t *b = create(sut);
  if (b == NULL) {
    return NULL;
  }
  weir_server_config cfg;
  weir_server_config_default(&cfg);
  set_sizes(&cfg.conn);
  cfg.max_clients = (uint32_t)max_conns;
  memcpy(cfg.server_key, SERVER_KEY, sizeof(cfg.server_key));

  uint8_t seed[32];
  const size_t size = weir_server_size(&cfg);
  b->server_rt = open_udp(b, port);
  b->server_mem = aligned_alloc(16, size);
  if (b->server_rt != NULL && weir_rt_random(seed, sizeof(seed)) == 0) {
    b->server = weir_server_init(b->server_mem, size, &cfg, seed,
                                 weir_rt_now_us());
  }
  if (b->server == NULL) {
    bench_close(b);
    return NULL;
  }
  return b;
}

static int open_client(bench_t *b, client_conn *c, uint64_t client_id) {
  weir_client_config cfg;
  weir_client_config_default(&cfg);
  set_sizes(&cfg.conn);

  const uint8_t user_data[WEIR_USER_DATA] = {0};
  uint8_t token_random[88];
  uint8_t client_random[32];
  uint8_t token[WEIR_TOKEN_SIZE];
  if (weir_rt_random(token_random, sizeof(token_random)) != 0 ||
      weir_rt_random(client_random, sizeof(client_random)) != 0 ||
      weir_token_write(token, sizeof(token), SERVER_KEY, cfg.version,
                       weir_rt_wall_s() + TOKEN_LIFETIME_S, client_id,
                       user_data, token_random) == 0) {
    return -1;
  }
  const size_t size = weir_client_size(&cfg);
  c->rt = open_udp(b, 0);
  c->client_mem = aligned_alloc(16, size);
  c->client = weir_client_init(c->client_mem, size, &cfg, token,
                               sizeof(token), client_random,
                               weir_rt_now_us());
  return c->rt != NULL && c->client != NULL ? 0 : -1;
}

static void *bench_connect(bk_sut *sut, const char *host, uint16_t port,
                           int conns) {
  bench_t *b = create(sut);
  if (b == NULL) {
    return NULL;
  }
  b->n_clients = conns;
  b->clients = calloc((size_t)conns, sizeof(*b->clients));
  b->server_addr_len = make_addr(b->server_addr, host, port);
  bool ok = b->clients != NULL && b->server_addr_len != 0;
  // 同じ client_id でつなぐと server は前の接続を終わらせる。client のプロセスが複数あっても重ならないよう、プロセスの番号を入れる。
  const uint64_t id_base = (uint64_t)getpid() << 32;
  for (int i = 0; ok && i < conns; ++i) {
    ok = open_client(b, &b->clients[i], id_base | (uint32_t)i) == 0;
  }
  if (!ok) {
    bench_close(b);
    return NULL;
  }
  return b;
}

static weir_conn *find_conn(const bench_t *b, int conn) {
  return b->server != NULL ? weir_server_conn(b->server, (uint32_t)conn)
                           : weir_client_conn(b->clients[conn].client);
}

static int bench_send(void *t, int conn, bool must_deliver, const void *data,
                      size_t len) {
  const weir_msg msg = {
      .lane = must_deliver ? LANE_MD : LANE_LT,
      .mode = must_deliver ? WEIR_RELIABLE_ORDERED : WEIR_UNRELIABLE_SEQUENCED,
      .slot = must_deliver ? 0 : LT_SLOT,
  };
  weir_conn *c = find_conn(t, conn);
  if (LT_ASKS_BUDGET && !must_deliver) {
    weir_budget budget;
    weir_budget_get(c, weir_rt_now_us(), &msg, len, &budget);
    if ((uint64_t)budget.safe_bytes + budget.probe_bytes < len) {
      return -1;
    }
  }
  return weir_send(c, &msg, data, len) == WEIR_OK ? 0 : -1;
}

static void drain(const bench_t *b, int conn) {
  weir_conn *c = find_conn(b, conn);
  weir_event ev[EVENT_BATCH];
  size_t n;
  while ((n = weir_poll(c, ev, EVENT_BATCH)) > 0) {
    for (size_t i = 0; i < n; ++i) {
      if (ev[i].type == WEIR_EV_MESSAGE) {
        bk_sut_on_receive(b->sut, conn, weir_recv_base(c) + ev[i].offset,
                          ev[i].length);
      }
    }
  }
}

static void pump_server(bench_t *b) {
  weir_rt_server_pump(b->server, b->server_rt, weir_rt_now_us(),
                      weir_rt_wall_s());
  weir_server_event ev;
  while (weir_server_poll(b->server, &ev, 1) > 0) {
    const int conn = (int)ev.client;
    if (ev.type == WEIR_SV_CONNECTED) {
      bk_sut_on_connect(b->sut, conn);
    } else if (ev.type == WEIR_SV_DISCONNECTED) {
      fprintf(stderr, NAME ": client %d disconnected: weir_disconnect_reason %u\n",
              conn, ev.reason);
      drain(b, conn);
      bk_sut_on_disconnect(b->sut, conn);
      weir_server_release(b->server, ev.client);
    }
  }
  for (uint32_t i = 0; i < weir_server_max_clients(b->server); ++i) {
    drain(b, (int)i);
  }
}

static void pump_client(bench_t *b, int conn) {
  client_conn *c = &b->clients[conn];
  weir_rt_client_pump(c->client, c->rt, b->server_addr, b->server_addr_len,
                      weir_rt_now_us());
  const uint32_t state = weir_client_state(c->client);
  if (state == WEIR_CLIENT_CONNECTED && !c->connect_reported) {
    c->connect_reported = true;
    bk_sut_on_connect(b->sut, conn);
  }
  drain(b, conn);
  if (state > WEIR_CLIENT_CONNECTED && !c->disconnect_reported) {
    c->disconnect_reported = true;
    fprintf(stderr,
            NAME ": conn %d ended: weir_client_state %u, weir_deny_reason %u\n",
            conn, state, weir_client_deny_reason(c->client));
    bk_sut_on_disconnect(b->sut, conn);
  }
}

static uint64_t next_timeout_us(const bench_t *b) {
  if (b->server != NULL) {
    return weir_server_next_timeout(b->server);
  }
  uint64_t next = UINT64_MAX;
  for (int i = 0; i < b->n_clients; ++i) {
    const uint64_t due = weir_client_next_timeout(b->clients[i].client);
    if (due < next) {
      next = due;
    }
  }
  return next;
}

// すぐ送れるメッセージがあれば、weir_*_next_timeout は 0 か過ぎた時刻を返す(proto/conn.c の weir_next_timeout)。
// そのときは待たずに送るので、tick の終わりの flush は要らない。
static int bench_service(void *t, uint64_t timeout_ns) {
  bench_t *b = t;
  int wait_ms = (int)(timeout_ns / 1000000u);
  // 期限がなければ -1
  const int due_ms = weir_rt_wait_ms(next_timeout_us(b), weir_rt_now_us());
  if (due_ms >= 0 && due_ms < wait_ms) {
    wait_ms = due_ms;
  }
  struct epoll_event ev;
  if (epoll_wait(b->epoll, &ev, 1, wait_ms) < 0 && errno != EINTR) {
    return -1;
  }
  if (b->server != NULL) {
    pump_server(b);
  }
  for (int i = 0; i < b->n_clients; ++i) {
    pump_client(b, i);
  }
  return 0;
}

// まだ ack されていないメッセージの量
static int64_t bench_send_queue(void *t, int conn) {
  weir_stats st = {0};
  weir_stats_get(find_conn(t, conn), &st);
  return st.queued_bytes;
}

static const bk_transport transport = {
    .name = NAME,
    .describe =
        "\"class_mapping\":{"
        "\"loss_tolerant\":{\"primitive\":\"" LT_PRIMITIVE "\","
        "\"delivery\":\"best_effort\",\"ordering\":\"ordered\","
        "\"realization\":\"native\"},"
        "\"must_deliver\":{\"primitive\":\"WEIR_RELIABLE_ORDERED (lane 1)\","
        "\"delivery\":\"reliable\",\"ordering\":\"ordered\","
        "\"realization\":\"native\"}},"
        "\"coalescing\":\"messages waiting at weir_emit share a datagram\","
        "\"cc_algo\":\"weir rate control on delay and loss, with pacing (default)\","
        "\"thread_model\":\"single\",\"encryption\":true,"
        "\"tuning\":["
        "{\"knob\":\"max_clients\",\"value\":\"connections of the run (sizing)\","
        "\"upstream_ref\":\"ffi/weir.h\"},"
        "{\"knob\":\"lane_count\",\"value\":\"2 (sizing, LT and MD)\","
        "\"upstream_ref\":\"ffi/weir.h\"}" LT_TUNING "]",
    .max_payload = MAX_PAYLOAD,
    .listen = bench_listen,
    .connect = bench_connect,
    .send = bench_send,
    .service = bench_service,
    .send_queue = bench_send_queue,
    .send_queue_unit = "bytes",
    .close = bench_close,
};

int main(int argc, char **argv) { return bk_sut_main(argc, argv, &transport); }
