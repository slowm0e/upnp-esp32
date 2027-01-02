// The speaker's own address: from the router, or a fixed one. A fixed address that does not fit the
// network would put the speaker out of reach. So the router has to answer on it, and if it does not,
// the speaker takes an address from the router instead, until it is offline the next time.
#include "board.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include "lwip/etharp.h"
#include <string.h>

static const char TAG[] = "address";
static esp_netif_t *netif;
static esp_timer_handle_t timer;
static net_address want;
static volatile enum { NOTHING, APPLY, CHECK } todo;    // what the timer does next. Only it changes the address
static volatile bool borrowed;      // the fixed address did not work, this one is from the router
static volatile bool trusted;       // the router itself confirmed that the fixed address fits
static int tries;

static void in(int ms, int what) {
    todo = what;
    esp_timer_stop(timer);
    esp_timer_start_once(timer, (uint64_t)ms * 1000);
}

// Runs in the network stack. Has a device with this address answered? If not, ask for it.
typedef struct { ip4_addr_t ip; bool found; } probe;
static esp_err_t look(void *arg) {
    probe *p = arg;
    struct netif *n = esp_netif_get_netif_impl(netif);
    struct eth_addr *mac;
    const ip4_addr_t *ip;
    p->found = etharp_find_addr(n, &p->ip, &mac, &ip) >= 0;
    if (!p->found) etharp_request(n, &p->ip);
    return ESP_OK;
}

bool address_taken(const char *ip) {
    probe p = {0};
    ip4addr_aton(ip, &p.ip);
    for (int i = 0; i < 5 && !p.found; i++) {
        if (i) port_sleep_ms(150);
        esp_netif_tcpip_exec(look, &p);
    }
    return p.found;
}

static void on_timer(void *arg) {
    (void)arg;
    int what = todo;
    todo = NOTHING;
    if (what == APPLY && want.fixed) {
        esp_netif_ip_info_t i;
        esp_netif_dns_info_t dns = {.ip.type = ESP_IPADDR_TYPE_V4};
        i.ip.addr = ipaddr_addr(want.ip);
        i.netmask.addr = ipaddr_addr(want.mask);
        i.gw.addr = ipaddr_addr(want.router);
        dns.ip.u_addr.ip4.addr = ipaddr_addr(want.dns);
        borrowed = false;
        esp_netif_dhcpc_stop(netif);
        esp_netif_set_ip_info(netif, &i);
        esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns);
    } else if (what == APPLY) {
        borrowed = false;
        esp_netif_dhcpc_start(netif);
    } else if (what == CHECK) {
        probe p = {0};
        ip4addr_aton(want.router, &p.ip);
        esp_netif_tcpip_exec(look, &p);
        if (p.found) return;
        if (++tries < 20) { in(500, CHECK); return; }
        ESP_LOGW(TAG, "%s does not answer, asking for an address instead of %s", want.router, want.ip);
        borrowed = true;
        esp_netif_dhcpc_start(netif);
    }
}

static void on_online(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)base; (void)id;
    const ip_event_got_ip_t *g = data;
    if (!want.fixed || trusted || todo == APPLY) return;
    if (!borrowed) {
        tries = 0;
        in(500, CHECK);
    } else if (g->ip_info.gw.addr == ipaddr_addr(want.router)) {
        trusted = true;             // it is the right network, the router was only slow to start
        in(0, APPLY);
    }
}

void address_offline(void) {
    trusted = false;
    if (want.fixed) in(0, APPLY);
}

void address_set(const net_address *a) {
    if (!memcmp(a, &want, sizeof want)) return;
    want = *a;
    trusted = false;
    in(1000, APPLY);                // the web page gets its answer first
}

bool address_get(net_address *now) {
    esp_netif_ip_info_t i = {0};
    esp_netif_dns_info_t d = {0};
    esp_netif_get_ip_info(netif, &i);
    esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, &d);
    now->fixed = want.fixed && !borrowed;
    esp_ip4addr_ntoa(&i.ip, now->ip, sizeof now->ip);
    esp_ip4addr_ntoa(&i.netmask, now->mask, sizeof now->mask);
    esp_ip4addr_ntoa(&i.gw, now->router, sizeof now->router);
    esp_ip4addr_ntoa(&d.ip.u_addr.ip4, now->dns, sizeof now->dns);
    return i.ip.addr != 0;
}

void address_init(esp_netif_t *n, int got_ip_event, const net_address *a) {
    netif = n;
    want = *a;
    esp_timer_create_args_t t = {.callback = on_timer, .name = "address"};
    ESP_ERROR_CHECK(esp_timer_create(&t, &timer));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, got_ip_event, on_online, NULL));
    todo = APPLY;
    on_timer(NULL);                 // before the network starts
}
