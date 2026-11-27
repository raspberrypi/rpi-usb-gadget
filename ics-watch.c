// SPDX-License-Identifier: Apache-2.0
// ICS watcher: toggle between "USB Gadget (client)" and "USB Gadget (shared)"
// using NetworkManager (libnm) + GLib
// ICS = "Internet Connection Sharing"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include <errno.h>
#include <poll.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>
#include <linux/if_packet.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <glib.h>
#include <glib/gprintf.h>
#include <gio/gio.h>
#include <NetworkManager.h>

static const char *ENV_DEBUG = "ICS_DEBUG";
static const char *ENV_IFACE = "USB_GADGET_IFACE";
static const char *IFACE = "usb0";
static const char *CLIENT_ID = "USB Gadget (client)";
static const char *SHARED_ID = "USB Gadget (shared)";

// ICS gateway addresses: Windows and macOS defaults, then every address
// NetworkManager hands out for a "shared" connection on a Linux host. NM
// gives its first shared link 10.42.0.1/24 and each further one the next
// free 10.42.N.1/24, so a host with several shared links (or one whose
// 10.42.0.0/24 is taken) serves the gadget from 10.42.1.1 or higher.
#define ICS_GW_WINDOWS 0xC0A88901u // 192.168.137.1
#define ICS_GW_MACOS   0xC0A80201u // 192.168.2.1
#define ICS_GW_NM(n)   ((10u << 24) | (42u << 16) | ((n) << 8) | 1u) // 10.42.n.1
#define ICS_GW_NM_N    256

// Tunables (seconds/ms)
static const guint  LOOP_MS             = 4000; // main loop tick
static const gint64 CLIENT_PROBE_MARGIN = 5;    // seconds beyond the profile's DHCP timeout before we give up on CLIENT
static const gint64 CLIENT_DHCP_DEFAULT = 45;   // NetworkManager's own DHCP timeout, used when the profile sets none (0)
static const gint64 BACKOFF_AFTER_FAIL  = 15;   // seconds to wait in SHARED after a failed CLIENT try
static const guint  BACKOFF_MAX_SHIFT   = 3;    // doubling per consecutive failure, up to 15 << 3 = 120 s
static const gint64 MINDWELL            = 2;    // anti-flap
static const gint64 GW_LOSS_GRACE       = 10;   // how long to tolerate a dead gateway in CLIENT
static const int    ARP_WAIT_MS         = 250;  // how long to wait for an ARP reply
static const guint  SWEEP_EVERY         = 8;    // SHARED probes between sweeps of every 10.42.N.1

static gboolean     g_debug     = FALSE;
static GMainLoop    *g_loop     = NULL;
static NMClient     *g_client   = NULL;

// State
static gint64 last_switch       = 0;
static gint64 client_deadline   = 0;  // 0 = not probing; otherwise time when CLIENT must have lease/gw
static gint64 backoff_until     = 0;  // 0 = no backoff; otherwise do not try CLIENT before this time
static guint  client_fails      = 0;  // consecutive failed CLIENT tries; reset when CLIENT works
static gint64 last_gw_ok        = 0;  // last time we saw a working gateway in CLIENT mode
static guint  sweep_tick        = 0;  // SHARED probes since CLIENT; the first one sweeps every 10.42.N.1

// --- helpers -----------------------------------------------------------------

static inline gint64 now_s(void) {
    return g_get_real_time() / G_USEC_PER_SEC;
}

static void log_msg(gboolean force, const char *fmt, ...) {
    if (!g_debug && !force) return;
    va_list ap;
    va_start(ap, fmt);
    GDateTime *dt = g_date_time_new_now_local();
    gchar *ts = g_date_time_format(dt, "%F %T");
    g_print("[ics-watch | %s] ", ts);
    g_vprintf(fmt, ap);
    g_print("\n");
    g_free(ts);
    g_date_time_unref(dt);
    va_end(ap);
}

static NMDevice *get_device(void) {
    NMDevice *d = nm_client_get_device_by_iface(g_client, IFACE);
    if (!d) {
        return NULL;
    }
    // A bridge over the gadget's RNDIS and ECM netdevs; plain ethernet
    // is kept for USB_GADGET_IFACE overrides.
    NMDeviceType t = nm_device_get_device_type(d);
    if (t == NM_DEVICE_TYPE_BRIDGE || t == NM_DEVICE_TYPE_ETHERNET) {
        return d;
    }

    return NULL;
}

static const char *get_active_con_id(NMDevice *dev) {
    NMActiveConnection *ac = nm_device_get_active_connection(dev);
    if (!ac) {
        return "";
    }
    const char *id = nm_active_connection_get_id(ac);
    return id ? id : "";
}

static NMConnection *conn_by_id(const char *id) {
    const GPtrArray *conns = nm_client_get_connections(g_client);
    for (guint i = 0; i < conns->len; i++) {
        NMConnection *c = g_ptr_array_index((GPtrArray *)conns, i);
        const char *cid = nm_connection_get_id(c);
        if (cid && g_strcmp0(cid, id) == 0) return c;
    }
    return NULL;
}

static gboolean is_active_id(const char *want_id) {
    NMDevice *dev = get_device();
    if (!dev)
        return FALSE;
    const char *id = get_active_con_id(dev);
    return id && g_strcmp0(id, want_id) == 0;
}

static gboolean is_transitioning(NMDevice *dev) {
    NMDeviceState s = nm_device_get_state(dev);
    return (s > NM_DEVICE_STATE_DISCONNECTED && s < NM_DEVICE_STATE_ACTIVATED);
}

typedef struct { char *name; } ActivateCtx;

static void on_activate_cb(GObject *src, GAsyncResult *res, gpointer user_data) {
    ActivateCtx *ctx = user_data;
    GError *err = NULL;
    NMActiveConnection *ac =
        nm_client_activate_connection_finish(NM_CLIENT(src), res, &err);
    if (!ac) {
        log_msg(FALSE, "Activate '%s' failed: %s", ctx->name, err ? err->message : "unknown");
        g_clear_error(&err);
    } else {
        log_msg(FALSE, "Activated '%s'", ctx->name);
    }
    g_free(ctx->name);
    g_free(ctx);
}

static gboolean up(const char *name) {
    // NULL is expected: the bridge only exists while a profile is active,
    // and NetworkManager creates it on activation.
    NMDevice *dev = get_device();

    if (is_active_id(name)) {
        log_msg(FALSE, "'%s' already active", name);
        return TRUE;
    } else if (dev && is_transitioning(dev)) {
        log_msg(FALSE, "Activation already in progress (state=%d); skip up('%s')",
                nm_device_get_state(dev), name);
        return TRUE; // treat as fine
    }
    
    NMConnection *c = conn_by_id(name);
    if (!c) {
        log_msg(FALSE, "up(): connection '%s' not found", name);
        return FALSE;
    }

    ActivateCtx *ctx = g_new0(ActivateCtx, 1);
    ctx->name = g_strdup(name);

    nm_client_activate_connection_async(
        g_client, c, dev, NULL, NULL, on_activate_cb, ctx);
    
    log_msg(FALSE, "Activating '%s'...", name);
    return TRUE;
}

typedef struct { GMainLoop *loop; gboolean ok; } DeactCtx;

static void on_deact_cb(GObject *src, GAsyncResult *res, gpointer user_data) {
    DeactCtx *ctx = user_data;
    GError *err = NULL;
    ctx->ok = nm_client_deactivate_connection_finish(NM_CLIENT(src), res, &err);
    if (!ctx->ok) {
        log_msg(FALSE, "Deactivate failed: %s", err ? err->message : "unknown");
        g_clear_error(&err);
    } else {
        log_msg(FALSE, "Deactivated connection");
    }
    if (ctx->loop)
        g_main_loop_quit(ctx->loop);
}

static gboolean quit_loop_cb(gpointer data) {
    g_main_loop_quit((GMainLoop *)data);
    return G_SOURCE_REMOVE;
}

static gboolean down_and_wait(const char *name, guint timeout_ms) {
    NMDevice *dev = get_device();
    if (!dev) {
        log_msg(FALSE, "down(): no device");
        return FALSE;
    }

    NMActiveConnection *ac = nm_device_get_active_connection(dev);
    if (!ac) {
        log_msg(FALSE, "down(): no active connection on device");
        return TRUE;
    }

    const char *active_id = nm_active_connection_get_id(ac);
    if (!active_id || g_strcmp0(active_id, name) != 0) {
        log_msg(FALSE, "down(): '%s' not active (active is '%s'), skipping",
             name, active_id ? active_id : "");
        return TRUE;
    }

    DeactCtx ctx = {0};
    ctx.loop = g_main_loop_new(NULL, FALSE);

    nm_client_deactivate_connection_async(g_client, ac, NULL, on_deact_cb, &ctx);

    guint to = g_timeout_add(timeout_ms, quit_loop_cb, ctx.loop);
    g_main_loop_run(ctx.loop);
    g_source_remove(to);
    g_main_loop_unref(ctx.loop);

    return ctx.ok;
}

static gboolean carrier_up(NMDevice *dev) {
    if (NM_IS_DEVICE_ETHERNET(dev)) {
        NMDeviceEthernet *eth = NM_DEVICE_ETHERNET(dev);
        return nm_device_ethernet_get_carrier(eth);
    }
    // Up when either port has a host attached
    if (NM_IS_DEVICE_BRIDGE(dev)) {
        return nm_device_bridge_get_carrier(NM_DEVICE_BRIDGE(dev));
    }
    return nm_device_get_state(dev) == NM_DEVICE_STATE_ACTIVATED;
}

static void ip4_config(NMDevice *dev, GPtrArray **addrs_out, const char **gw_out) {
    *gw_out = NULL;
    *addrs_out = g_ptr_array_new_with_free_func(g_free);

    NMIPConfig *cfg = nm_device_get_ip4_config(dev);
    if (!cfg)
        return;

    const GPtrArray *addrs = nm_ip_config_get_addresses(cfg);
    if (addrs) {
        for (guint i = 0; i < addrs->len; i++) {
            NMIPAddress *ipa = g_ptr_array_index((GPtrArray *)addrs, i);
            const char *s = nm_ip_address_get_address(ipa);
            if (s)
                g_ptr_array_add(*addrs_out, g_strdup(s));
        }
    }
    const char *gw = nm_ip_config_get_gateway(cfg);
    if (gw) *gw_out = gw;
}

// Comma-separated addresses for logging. g_strjoinv() would need a
// NULL-terminated array, which a GPtrArray's pdata is not.
static gchar *join_addrs(const GPtrArray *addrs) {
    GString *s = g_string_new(NULL);
    for (guint i = 0; i < addrs->len; i++) {
        if (i)
            g_string_append_c(s, ',');
        g_string_append(s, g_ptr_array_index((GPtrArray *)addrs, i));
    }
    if (s->len == 0)
        g_string_assign(s, "(none)");
    return g_string_free(s, FALSE);
}

static gboolean has_non_apipa(GPtrArray *addrs) {
    for (guint i = 0; i < addrs->len; i++) {
        const char *s = addrs->pdata[i];
        if (g_str_has_prefix(s, "169.254."))
            continue;
        return TRUE;
    }
    return FALSE;
}

// Broadcast an ARP request on IFACE for each of the n targets (network byte
// order) at once, then wait up to ARP_WAIT_MS for a reply from any of them.
// Returns TRUE if one answered and writes its address to *who.
static gboolean arp_probe(const in_addr_t *targets, size_t n, in_addr_t *who) {
    gboolean found = FALSE;
    int fd = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC, htons(ETH_P_ARP));
    if (fd < 0) {
        log_msg(FALSE, "ARP socket: %s", g_strerror(errno));
        return FALSE;
    }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    g_strlcpy(ifr.ifr_name, IFACE, sizeof(ifr.ifr_name));
    if (ioctl(fd, SIOCGIFINDEX, &ifr) != 0) {
        log_msg(FALSE, "ARP: cannot get %s index: %s", IFACE, g_strerror(errno));
        goto out;
    }
    int ifindex = ifr.ifr_ifindex;
    if (ioctl(fd, SIOCGIFHWADDR, &ifr) != 0) {
        log_msg(FALSE, "ARP: cannot get %s MAC: %s", IFACE, g_strerror(errno));
        goto out;
    }
    unsigned char mac[ETH_ALEN];
    memcpy(mac, ifr.ifr_hwaddr.sa_data, ETH_ALEN);   // ifr_hwaddr and ifr_addr share storage

    // Our own address as sender; 0.0.0.0 (an RFC 5227 probe) if we have none yet
    in_addr_t self = 0;
    ifr.ifr_addr.sa_family = AF_INET;
    if (ioctl(fd, SIOCGIFADDR, &ifr) == 0)
        self = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr;

    struct sockaddr_ll sll;
    memset(&sll, 0, sizeof(sll));
    sll.sll_family   = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_ARP);
    sll.sll_ifindex  = ifindex;
    if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
        log_msg(FALSE, "ARP bind: %s", g_strerror(errno));
        goto out;
    }
    sll.sll_halen = ETH_ALEN;                        // send to the broadcast address
    memset(sll.sll_addr, 0xff, ETH_ALEN);

    struct ether_arp req;
    memset(&req, 0, sizeof(req));
    req.arp_hrd = htons(ARPHRD_ETHER);
    req.arp_pro = htons(ETH_P_IP);
    req.arp_hln = ETH_ALEN;
    req.arp_pln = 4;
    req.arp_op  = htons(ARPOP_REQUEST);
    memcpy(req.arp_sha, mac, ETH_ALEN);
    memcpy(req.arp_spa, &self, 4);

    for (size_t i = 0; i < n; i++) {
        if (targets[i] == self)
            continue;                                // no need to ask for our own address
        memcpy(req.arp_tpa, &targets[i], 4);
        // a dropped request just means that target is not asked this round
        (void)sendto(fd, &req, sizeof(req), 0, (struct sockaddr *)&sll, sizeof(sll));
    }

    gint64 deadline = g_get_monotonic_time() + (gint64)ARP_WAIT_MS * 1000;
    for (;;) {
        gint64 left_ms = (deadline - g_get_monotonic_time()) / 1000;
        if (left_ms <= 0)
            break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int r = poll(&pfd, 1, (int)left_ms);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;

        struct ether_arp rep;
        ssize_t len = recv(fd, &rep, sizeof(rep), 0);
        if (len < (ssize_t)sizeof(rep) || ntohs(rep.arp_op) != ARPOP_REPLY)
            continue;
        in_addr_t spa;
        memcpy(&spa, rep.arp_spa, 4);
        for (size_t i = 0; i < n; i++) {
            if (spa == targets[i]) {
                if (who)
                    *who = spa;
                found = TRUE;
                goto out;
            }
        }
    }

out:
    close(fd);
    return found;
}

// does the gateway at this address (dotted quad) answer ARP?
static gboolean gw_answers_arp(const char *gw) {
    struct in_addr a;
    if (inet_pton(AF_INET, gw, &a) != 1)
        return FALSE;
    return arp_probe(&a.s_addr, 1, NULL);
}

// Is an ICS gateway answering ARP? The likely ones are asked every time; a
// full check also asks every address NetworkManager hands out for a shared
// link (10.42.N.1).
static gboolean ics_gw_is_reachable(gboolean full) {
    in_addr_t gws[2 + ICS_GW_NM_N];
    size_t n = 0;
    gws[n++] = htonl(ICS_GW_WINDOWS);
    gws[n++] = htonl(ICS_GW_MACOS);
    for (guint32 i = 0; i < (full ? ICS_GW_NM_N : 1); i++)
        gws[n++] = htonl(ICS_GW_NM(i));

    in_addr_t who = 0;
    if (!arp_probe(gws, n, &who))
        return FALSE;
    char buf[INET_ADDRSTRLEN];
    struct in_addr a = { .s_addr = who };
    log_msg(FALSE, "ICS gateway %s answered ARP",
            inet_ntop(AF_INET, &a, buf, sizeof(buf)) ? buf : "?");
    return TRUE;
}

// How long a CLIENT try may take: the client profile's own DHCP timeout (set by
// rpi-usb-gadget) plus a margin for NetworkManager to start its DHCP client.
// The deadline starts after the profile is activated, so the margin only has
// to cover that start-up.
static gint64 client_probe_window(void) {
    NMConnection *c = conn_by_id(CLIENT_ID);
    NMSettingIPConfig *ip4 = c ? nm_connection_get_setting_ip4_config(c) : NULL;
    gint64 t = ip4 ? nm_setting_ip_config_get_dhcp_timeout(ip4) : 0;
    return (t > 0 ? t : CLIENT_DHCP_DEFAULT) + CLIENT_PROBE_MARGIN;
}

// A CLIENT try failed: do not try again before a backoff that doubles with each
// consecutive failure, so a host that answers ARP but never DHCP is retried ever
// more rarely. Returns the backoff, in seconds.
static gint64 start_backoff(gint64 now) {
    gint64 b = BACKOFF_AFTER_FAIL << (client_fails < BACKOFF_MAX_SHIFT ? client_fails : BACKOFF_MAX_SHIFT);
    client_fails++;
    backoff_until = now + b;
    return b;
}

static void maybe_switch(const char *target) {
    NMDevice *dev = get_device();
    if (!dev) {
        log_msg(FALSE, "maybe_switch(): device not found");
        return;
    }

    const char *active = get_active_con_id(dev);
    if (g_strcmp0(active, target) == 0) {
        log_msg(FALSE, "maybe_switch(): already on %s", target);
        return;
    }
    gint64 t = now_s();
    if (t - last_switch < MINDWELL) {
        log_msg(FALSE, "maybe_switch(): switch too recent");
        return;
    }

    const char *other = (g_strcmp0(target, SHARED_ID) == 0) ? CLIENT_ID : SHARED_ID;
    log_msg(FALSE, "Switching to %s", target);

    if (down_and_wait(other, 5000)) {
        last_switch = now_s();
        if (up(target)) {
            if (g_strcmp0(target, CLIENT_ID) == 0) {
                const gint64 window = client_probe_window();
                client_deadline = now_s() + window;
                last_gw_ok = 0; // <- reset; we haven't proved the GW yet
                log_msg(TRUE, "Trying DHCP client mode (deadline in %lds)", (long)window);
            } else {
                client_deadline = 0;
                log_msg(TRUE, "Switched to shared mode");
            }
        }
    } else {
        log_msg(FALSE, "failed to drop other profile; not switching");
    }
}

// --- main loop -------------------------------------------------------------

static gboolean periodic_check(gpointer user_data) {
    (void)user_data;

    NMDevice *dev = get_device();
    if (!dev) {
        // No bridge means no active profile, e.g. midway through a switch
        if (client_deadline != 0) {
            const gint64 backoff = start_backoff(now_s());
            log_msg(FALSE, "CLIENT dropped; back to SHARED, backoff %lds", (long)backoff);
            client_deadline = 0;
        }
        log_msg(FALSE, "No device %s; bringing up SHARED", IFACE);
        if (up(SHARED_ID)) {
            last_switch = now_s();
        }
        return G_SOURCE_CONTINUE;
    }

    const char *name = get_active_con_id(dev);

    // No profile yet: start by trying SHARED once (then logic below handles fallback/backoff)
    if (!name || *name == '\0') {
        if (!is_transitioning(dev)) {
            if (client_deadline != 0) {
                // a CLIENT try was in progress and its profile is gone: that is a failure too
                const gint64 backoff = start_backoff(now_s());
                log_msg(FALSE, "CLIENT dropped; back to SHARED, backoff %lds", (long)backoff);
                client_deadline = 0;
            }
            log_msg(FALSE, "No active profile; bringing up SHARED");
            if (up(SHARED_ID)) {
                last_switch = now_s();
            }
        } else {
            log_msg(FALSE, "Activation in progress; not reissuing up()");
        }
        return G_SOURCE_CONTINUE;
    } else if (!carrier_up(dev)) {
        log_msg(FALSE, "Link down");
        // Unlike ethernet, a bridge keeps its profile without carrier;
        // return to SHARED so the next host starts from the default.
        // The probe window covers the ports rejoining after a switch.
        if (g_strcmp0(name, CLIENT_ID) == 0 && now_s() >= client_deadline) {
            client_deadline = 0;
            maybe_switch(SHARED_ID);
        }
        return G_SOURCE_CONTINUE;
    }

    GPtrArray *addrs = NULL;
    const char *gw = NULL;
    ip4_config(dev, &addrs, &gw);

    if (g_strcmp0(name, CLIENT_ID) == 0) {
        // CLIENT mode
        sweep_tick = 0;   // the next SHARED probe sweeps everything again
        const gboolean ok_ip = has_non_apipa(addrs);
        const gint64   now   = now_s();

        // If we don't even have a non-APIPA or a default GW yet, keep probing until deadline expires.
        if (!ok_ip || !gw) {
            if (client_deadline == 0)
                client_deadline = now + client_probe_window();
            const gint64 left = client_deadline - now;
            gchar *joined = join_addrs(addrs);
            if (left > 0) {
                log_msg(FALSE, "CLIENT waiting: addrs=%s gw=%s (deadline %lds)",
                        joined, gw ? gw : "(none)", (long)left);
            } else {
                const gint64 backoff = start_backoff(now);
                log_msg(FALSE, "CLIENT failed (APIPA/no GW); back to SHARED, backoff %lds",
                        (long)backoff);
                client_deadline = 0;
                maybe_switch(SHARED_ID);
            }

            g_free(joined);
            g_ptr_array_free(addrs, TRUE);
            return G_SOURCE_CONTINUE;
        }

        // We have non-APIPA and a GW configured — validate that the GW actually answers ARP.
        if (gw_answers_arp(gw)) {
            last_gw_ok = now;
            client_fails = 0;
            client_deadline = 0;
            gchar *joined = join_addrs(addrs);
            log_msg(FALSE, "CLIENT OK: addrs=%s gw=%s", joined, gw);
            g_free(joined);
            g_ptr_array_free(addrs, TRUE);
            return G_SOURCE_CONTINUE;
        }

        // GW not responding; hold CLIENT for a short grace, then fall back to SHARED.
        if (last_gw_ok == 0)
            last_gw_ok = now; // start the grace window the first time it fails
        const gint64 since_ok = now - last_gw_ok;
        const gint64 left = (since_ok < GW_LOSS_GRACE) ? (GW_LOSS_GRACE - since_ok) : 0;

        if (left > 0) {
            gchar *joined = join_addrs(addrs);
            log_msg(FALSE, "CLIENT: GW %s not responding; grace %lds left (addrs=%s)",
                    gw, (long)left, joined);
            g_free(joined);
        } else {
            const gint64 backoff = start_backoff(now);
            log_msg(FALSE, "CLIENT: GW %s lost for >=%lds; back to SHARED (backoff %lds)",
                    gw, (long)GW_LOSS_GRACE, (long)backoff);
            client_deadline = 0;
            maybe_switch(SHARED_ID);
        }

        g_ptr_array_free(addrs, TRUE);
        return G_SOURCE_CONTINUE;
    }
    
    if (g_strcmp0(name, SHARED_ID) == 0) {
        // SHARED: stay put unless backoff expired AND ICS GW looks present -> try CLIENT once
        gchar *joined = join_addrs(addrs);
        log_msg(FALSE, "SHARED: addrs=%s", joined); g_free(joined);

        if (now_s() >= backoff_until && ics_gw_is_reachable(sweep_tick++ % SWEEP_EVERY == 0)) {
            log_msg(FALSE, "SHARED: ICS GW responded; trying CLIENT");
            maybe_switch(CLIENT_ID);
        } else if (now_s() < backoff_until) {
            log_msg(FALSE, "SHARED: backoff active (%lds left)", (long)(backoff_until - now_s()));
        } else {
            log_msg(FALSE, "SHARED: no ICS GW; staying");
        }

        g_ptr_array_free(addrs, TRUE);
        return G_SOURCE_CONTINUE;
    }

    g_ptr_array_free(addrs, TRUE);
    return G_SOURCE_CONTINUE;
}

// --- boilerplate -----------------------------------------------------------

static void on_sigint(int signum) {
    (void)signum;
    log_msg(TRUE, "SIGINT received, exiting");
    if (g_loop)
        g_main_loop_quit(g_loop);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    const char *dbg = g_getenv(ENV_DEBUG);
    g_debug = (dbg && strcmp(dbg, "0") != 0);

    const char *iface_env = g_getenv(ENV_IFACE);
    if (iface_env && *iface_env)
        IFACE = iface_env;

    GError *err = NULL;
    g_client = nm_client_new(NULL, &err);
    if (!g_client) {
        g_printerr("Failed to create NMClient: %s\n", err ? err->message : "unknown error");
        g_clear_error(&err);
        return 1;
    }

    log_msg(TRUE, "Starting ICS watcher (debug=%d) on %s", g_debug, IFACE);

    g_loop = g_main_loop_new(NULL, FALSE);
    g_timeout_add(LOOP_MS, periodic_check, NULL);

    // SIGINT
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);

    g_main_loop_run(g_loop);

    g_main_loop_unref(g_loop);
    g_clear_object(&g_client);
    return 0;
}
