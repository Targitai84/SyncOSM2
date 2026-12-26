/* Host tests for message encoding. No vehicle services are contacted. */
#include <assert.h>
#include <stdarg.h>
#include <string.h>
#include "../cluster.c"

static unsigned sent_cmd, sent_len;
static char sent_queue[64];
static uint8_t sent[0x1a88];

int gps_ns_send(const char *queue, const char *source, unsigned cmd,
                const void *data, unsigned len)
{
    (void)source;
    assert(len <= sizeof(sent));
    snprintf(sent_queue, sizeof(sent_queue), "%s", queue);
    sent_cmd = cmd; sent_len = len;
    memcpy(sent, data, len);
    return 0;
}

void navlog(const char *fmt, ...) { (void)fmt; }
int navlog_enabled(void) { return 0; }

static uint32_t get32(const uint8_t *p)
{
    uint32_t v; memcpy(&v, p, 4); return v;
}

int main(void)
{
    maneuver_t m;
    uint8_t p[40];
    memset(&m, 0, sizeof(m));
    m.type = MV_LEFT;
    symbol(p, &m, 250);
    assert(get32(p) == 250 && p[12] == 1 && p[13] == 0x40);
    assert(get32(p + 16) == 6 && p[33] == 4);
    assert(nav_msg(CLUSTER_FORD, 0x5009, p, sizeof(p)) == 0);
    assert(!strcmp(sent_queue, "VS_CLUSTER_PROXY") && sent_cmd == 0x5002);
    assert(sent_len == 0x1a88 && get32(sent) == 0x5009 && sent[8 + 13] == 0x40);
    assert(nav_msg(CLUSTER_GAL, 0x5009, p, sizeof(p)) == 0);
    assert(!strcmp(sent_queue, "GAL Application") && sent_cmd == 0x3018);
    assert(sent_len == 0x118 && get32(sent) == 0x5009);
    assert(status_msg(CLUSTER_GAL, 0) == 0 && sent[8] == 0);
    m.type = MV_KEEP_RIGHT;
    symbol(p, &m, 700);
    assert(get32(p + 16) == 27 && p[12] == 2 && p[20] == 0xc0 && p[33] == 5);
    m.type = MV_ROUNDABOUT; m.exit_no = 1;
    symbol(p, &m, 10);
    assert(get32(p + 16) == 20 && p[13] == 0xc0);
    cluster_set_mode(CLUSTER_GAL);
    cluster_set_mode(99);
    assert(cluster_mode() == CLUSTER_GAL);
    return 0;
}
