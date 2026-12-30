// SPDX-License-Identifier: GPL-2.0-only
/*
 * AR8337/QCA8337 hardware NAT as a loadable module for an unmodified OpenWrt
 *
 * Runs the offload core of the patch series without changing the kernel, the
 * switch driver or the Ethernet driver:
 *  - the switch registers are reached over the MDIO bus of the switch, with the
 *    same locking as the switch driver
 *  - VLAN members and MAC addresses are looked up in the switch itself
 *  - the switch delivers translated downloads for Wi-Fi clients to port 0.
 *    An ingress hook forwards them to the radio or the LAN bridge.
 *  - the flowtable reaches the module through the indirect offload hook, which
 *    the kernel uses for interfaces without ndo_setup_tc
 * Nothing is written to flash. Unloading restores the switch registers.
 */
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/inetdevice.h>
#include <linux/ip.h>
#include <linux/netfilter_netdev.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/phy.h>
#include <linux/random.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/xarray.h>
#include <net/netfilter/nf_flow_table.h>

#include "ar8327_hnat.c"

#define SW_REG_ID		0x0000
#define   SW_ID_CHIP		GENMASK(15, 8)
#define   SW_ID_AR8337		0x13
#define SW_REG_ATU_DATA(i)	(0x0600 + 4 * (i))
#define   SW_ATU1_PORTS		GENMASK(22, 16)
#define   SW_ATU2_VID		GENMASK(19, 8)
#define   SW_ATU2_STATUS	GENMASK(3, 0)
#define SW_REG_ATU_FUNC		0x060c
#define   SW_ATU_SEARCH		7
#define SW_REG_VTU_FUNC0	0x0610
#define   SW_VTU0_VALID		BIT(20)
#define   SW_VTU0_MODE(v, p)	(((v) >> (4 + 2 * (p))) & 3)
#define SW_REG_VTU_FUNC1	0x0614
#define   SW_VTU1_VID		GENMASK(27, 16)
#define   SW_VTU_GET_ONE	6
#define SW_BUSY			BIT(31)

#define IP_ANY_FRAGMENT		0x3fff	/* more fragments, or an offset */

enum { MODE_KEEP, MODE_UNTAG, MODE_TAG, MODE_NONE };

static char *dev = "eth0";
module_param(dev, charp, 0444);
MODULE_PARM_DESC(dev, "Ethernet interface on switch port 0");
static char *bus = "";
module_param(bus, charp, 0444);
MODULE_PARM_DESC(bus, "MDIO bus of the switch, empty to use the device tree");
static bool wifi_upload;
module_param(wifi_upload, bool, 0444);
MODULE_PARM_DESC(wifi_upload, "Try hardware uploads on named Wi-Fi interfaces");
static bool wifi = true;
module_param(wifi, bool, 0444);
MODULE_PARM_DESC(wifi, "Let the switch translate downloads for Wi-Fi clients");

static struct {
	struct net_device *dev;
	struct mii_bus *bus;
	struct ar8327_hnat *h;
} sw;

/* ---- Wi-Fi clients ---- */

#define WL_PORTS	8	/* Wi-Fi interfaces held for direct delivery */

enum wl_skip_reason {
	WL_DEVICE, WL_PROTOCOL, WL_SEGMENT, WL_SIZE_CSUM, WL_MAC, WL_NO_RULE,
	WL_PORT, WL_PROBE, WL_SKIP_COUNT
};

static struct {
	struct mutex lock;		/* bridge, hook and port updates */
	struct net_device *br;		/* LAN bridge, NULL until one is seen */
	struct net_device *lan;		/* its port on the switch, eth0.x */
	u16 vid;
	struct nf_hook_ops down, up[WL_PORTS];
	atomic_long_t n_up, bytes_up, n_back, batch_bytes;
	atomic_long_t skipped[WL_SKIP_COUNT];
	struct net_device *port[WL_PORTS];
	atomic_long_t n_down, n_direct;
	u32 seed;
} wl = {
	.lock = __MUTEX_INITIALIZER(wl.lock),
};

enum wl_state { WL_READY, WL_WAIT, WL_ACTIVE, WL_FAILED, WL_RETURNED };
/* Only a regular TCP/UDP datagram that fits the LAN device is eligible.
 * Leave setup, teardown, fragments and unsupported aggregates to Linux.
 */
struct wl_packet {
	u32 src, dst, seq, ack;
	u16 sport, dport, data;
	u8 proto;
};

static struct {
	spinlock_t lock;
	enum wl_state state;
	struct wl_packet packet;
	unsigned long deadline;
} probe = { .lock = __SPIN_LOCK_UNLOCKED(probe.lock) };

static unsigned int wl_up(void *priv, struct sk_buff *skb,
			  const struct nf_hook_state *state);

/* Keep only ports named in redirect actions. The caller holds wl.lock. */
static void wl_port_add(struct net_device *dev)
{
	int i, slot = -1;

	if (dev == wl.br)
		return;
	for (i = 0; i < WL_PORTS; i++) {
		if (wl.port[i] == dev)
			return;
		if (!wl.port[i] && slot < 0)
			slot = i;
	}
	if (slot >= 0) {
		if (wifi_upload) {
			wl.up[slot] = (struct nf_hook_ops){
				.hook = wl_up, .dev = dev, .pf = NFPROTO_NETDEV,
				.hooknum = NF_NETDEV_INGRESS, .priority = -100,
			};
			if (nf_register_net_hook(&init_net, &wl.up[slot]))
				wl.up[slot].dev = NULL;
		}
		dev_hold(dev);
		WRITE_ONCE(wl.port[slot], dev);
	}
}

/*
 * A client can move without the flow being replaced. Ask the bridge for the
 * current first hop under the ingress hook's RCU read lock. Leave unknown
 * destinations, VLAN handling and ports without a direct rule to the bridge.
 */
static struct net_device *wl_destination(struct net_device *br, const u8 *mac)
{
	struct net_device_path_ctx ctx = { .dev = br };
	struct net_device_path path = {};
	int i;

	if (!br->netdev_ops->ndo_fill_forward_path || br_vlan_enabled(br))
		return br;
	ether_addr_copy(ctx.daddr, mac);
	if (br->netdev_ops->ndo_fill_forward_path(&ctx, &path) ||
	    path.type != DEV_PATH_BRIDGE || !ctx.dev)
		return br;
	for (i = 0; i < WL_PORTS; i++) {
		struct net_device *port = READ_ONCE(wl.port[i]);

		if (port == ctx.dev)
			return port;
	}
	return br;
}

static bool wl_packet(struct sk_buff *skb, struct wl_packet *p)
{
	const struct iphdr *ip;
	const struct tcphdr *th;
	const struct udphdr *uh;
	unsigned int len;

	if (!pskb_may_pull(skb, sizeof(*ip) + sizeof(*uh)))
		return false;
	ip = (const struct iphdr *)skb->data;
	len = ntohs(ip->tot_len);
	if (ip->version != 4 || ip->ihl != 5 || ip->ttl <= 1 ||
	    (ip->frag_off & htons(IP_ANY_FRAGMENT)) ||
	    len < sizeof(*ip) + sizeof(*uh) || len > skb->len)
		return false;
	p->src = ntohl(ip->saddr);
	p->dst = ntohl(ip->daddr);
	p->proto = ip->protocol;
	uh = (const struct udphdr *)(ip + 1);
	p->sport = ntohs(uh->source);
	p->dport = ntohs(uh->dest);
	if (p->proto == IPPROTO_UDP)
		return uh->check && ntohs(uh->len) == len - sizeof(*ip);
	if (p->proto != IPPROTO_TCP || len < sizeof(*ip) + sizeof(*th) ||
	    !pskb_may_pull(skb, sizeof(*ip) + sizeof(*th)))
		return false;
	th = (const struct tcphdr *)(skb->data + sizeof(*ip));
	if (!th->ack || th->syn || th->rst || th->fin || th->doff < 5 ||
	    len < sizeof(*ip) + th->doff * 4)
		return false;
	p->seq = ntohl(th->seq);
	p->ack = ntohl(th->ack_seq);
	p->data = len - sizeof(*ip) - th->doff * 4;
	return true;
}

/* The ingress hook holds RCU. Only published hardware entries are visible. */
static struct hnat_flow *wl_lookup(const struct wl_packet *p, const u8 *src)
{
	struct hnat_flow *flow;
	const struct hnat_key *k;
	unsigned int i;

	i = hnat_upload_slot(p->src, p->dst, p->sport, p->dport, p->proto);
	hlist_for_each_entry_rcu(flow, &sw.h->upload[i], upload_node) {
		k = &flow->key;
		if (k->priv_ip == p->src && k->remote_ip == p->dst &&
		    k->priv_port == p->sport && k->remote_port == p->dport &&
		    k->proto == p->proto &&
		    ether_addr_equal(flow->half[HNAT_IN].rule.dmac, src))
			return flow;
	}
	return NULL;
}

static bool wl_same_stream(const struct wl_packet *p, bool reply)
{
	const struct wl_packet *q = &probe.packet;

	return p->proto == IPPROTO_TCP &&
	       p->src == (reply ? q->dst : q->src) &&
	       p->dst == (reply ? q->src : q->dst) &&
	       p->sport == (reply ? q->dport : q->sport) &&
	       p->dport == (reply ? q->sport : q->dport);
}

/* Submit one real data segment. Until a translated ACK covers it, all
 * other packets use Linux. A retransmit must never count as confirmation.
 */
static bool wl_try_upload(const struct wl_packet *p, bool batch)
{
	bool send = false;
	u32 end;

	if (READ_ONCE(probe.state) == WL_ACTIVE)
		return true;
	spin_lock_bh(&probe.lock);
	if (probe.state == WL_READY && !batch && p->proto == IPPROTO_TCP && p->data >= 512) {
		probe.packet = *p;
		probe.deadline = jiffies + 2 * HZ;
		WRITE_ONCE(probe.state, WL_WAIT);
		send = true;
	} else if (probe.state == WL_WAIT) {
		end = probe.packet.seq + probe.packet.data;
		if (time_after_eq(jiffies, probe.deadline) ||
		    (wl_same_stream(p, false) && p->data &&
		     (s32)(p->seq - end) < 0 &&
		     (s32)(p->seq + p->data - probe.packet.seq) > 0))
			WRITE_ONCE(probe.state, WL_FAILED);
	}
	spin_unlock_bh(&probe.lock);
	return send;
}

static void wl_check_ack(struct sk_buff *skb)
{
	struct wl_packet p = {};

	if (READ_ONCE(probe.state) != WL_WAIT || !wl_packet(skb, &p))
		return;
	spin_lock_bh(&probe.lock);
	if (probe.state == WL_WAIT && wl_same_stream(&p, true)) {
		if (time_after_eq(jiffies, probe.deadline))
			WRITE_ONCE(probe.state, WL_FAILED);
		else if ((s32)(p.ack - (probe.packet.seq + probe.packet.data)) >= 0)
			WRITE_ONCE(probe.state, WL_ACTIVE);
	}
	spin_unlock_bh(&probe.lock);
}

/* Count bytes at the first failed condition. Only IPv4 on a named port
 * enters these counters. Misses include traffic before NAPT installation.
 */
static unsigned int wl_skip(const struct sk_buff *skb, enum wl_skip_reason reason)
{
	atomic_long_add(skb->len, &wl.skipped[reason]);
	return NF_ACCEPT;
}

/* Linux splits a TCP GRO buffer in the normal transmit path before the
 * non-TSO switch port sees it. Check the MTU of a segment, not the batch.
 * Do not change the skb on paths that may fall back to the IP stack.
 */
static bool wl_tcp_batch(struct sk_buff *skb, const struct wl_packet *p,
			 unsigned int mtu)
{
	const struct skb_shared_info *sh = skb_shinfo(skb);
	const unsigned int allowed = SKB_GSO_TCPV4 | SKB_GSO_TCP_FIXEDID |
				     SKB_GSO_TCP_ECN | SKB_GSO_FRAGLIST;
	unsigned int hdr = skb->len - p->data;

	return p->proto == IPPROTO_TCP && !skb->encapsulation &&
	       (sh->gso_type & SKB_GSO_TCPV4) && !(sh->gso_type & ~allowed) &&
	       sh->gso_segs > 1 && sh->gso_size + hdr <= mtu &&
	       (sh->gso_segs - 1U) * sh->gso_size < p->data &&
	       (unsigned int)sh->gso_segs * sh->gso_size >= p->data &&
	       pskb_may_pull(skb, hdr);
}

static unsigned int wl_up(void *priv, struct sk_buff *skb,
			  const struct nf_hook_state *state)
{
	struct net_device *br = READ_ONCE(wl.br);
	struct net_device *lan = READ_ONCE(wl.lan);
	unsigned int bytes = skb->len, packets = 1;
	struct wl_packet p = {};
	const struct ethhdr *eth;
	bool batch;

	if (skb->protocol != htons(ETH_P_IP))
		return NF_ACCEPT;
	if (!br || !lan || !netif_running(lan) || !netif_carrier_ok(lan) ||
	    skb_vlan_tag_present(skb) || skb_shared(skb))
		return wl_skip(skb, WL_DEVICE);
	if (!wl_packet(skb, &p))
		return wl_skip(skb, WL_PROTOCOL);
	batch = skb_is_gso(skb);
	if (batch) {
		if (!wl_tcp_batch(skb, &p, READ_ONCE(lan->mtu)))
			return wl_skip(skb, WL_SEGMENT);
		packets = skb_shinfo(skb)->gso_segs;
		bytes += (packets - 1) * (skb->len - p.data);
	} else if (skb->len > READ_ONCE(lan->mtu) ||
		   skb->ip_summed == CHECKSUM_PARTIAL) {
		return wl_skip(skb, WL_SIZE_CSUM);
	}
	eth = eth_hdr(skb);
	if (!ether_addr_equal(eth->h_dest, br->dev_addr))
		return wl_skip(skb, WL_MAC);
	if (!wl_lookup(&p, eth->h_source))
		return wl_skip(skb, WL_NO_RULE);
	if (wl_destination(br, eth->h_source) != state->in)
		return wl_skip(skb, WL_PORT);
	if (!wl_try_upload(&p, batch))
		return wl_skip(skb, WL_PROBE);

	if (batch) {
		skb_set_transport_header(skb, sizeof(struct iphdr));
		atomic_long_add(bytes, &wl.batch_bytes);
	}
	atomic_long_add(packets, &wl.n_up);
	atomic_long_add(bytes, &wl.bytes_up);
	skb_push(skb, ETH_HLEN);
	skb->dev = lan;
	skb_forward_csum(skb);
	skb_clear_tstamp(skb);
	dev_queue_xmit(skb);
	return NF_STOLEN;
}

/* A returned upload must neither be sent back nor move the bridge's
 * client entry to the Ethernet port. Route it once as local bridge input.
 * The upload hook runs only on radio ingress, never on this bridge.
 */
static unsigned int wl_return(struct sk_buff *skb, struct net_device *br)
{
	struct wl_packet p = {};

	if (READ_ONCE(probe.state) == WL_READY ||
	    !wl_packet(skb, &p) || !wl_lookup(&p, eth_hdr(skb)->h_source))
		return NF_ACCEPT;
	spin_lock_bh(&probe.lock);
	WRITE_ONCE(probe.state, WL_RETURNED);
	spin_unlock_bh(&probe.lock);
	atomic_long_inc(&wl.n_back);
	__vlan_hwaccel_clear_tag(skb);
	skb->dev = br;
	skb->pkt_type = PACKET_HOST;
	netif_rx(skb);
	return NF_STOLEN;
}

/*
 * The queues of mac80211 want a hash per connection. The one of the kernel dissects
 * the packet and costs more than the NAT. Any keyed hash will do.
 */
static void wl_set_hash(struct sk_buff *skb)
{
	const struct iphdr *iph;

	if (!pskb_may_pull(skb, sizeof(*iph) + sizeof(u32)))
		return;
	iph = (const struct iphdr *)skb->data;
	if (iph->version != 4 || iph->ihl != 5 ||
	    (iph->frag_off & htons(IP_ANY_FRAGMENT)) ||
	    (iph->protocol != IPPROTO_TCP && iph->protocol != IPPROTO_UDP))
		return;
	__skb_set_sw_hash(skb, jhash_3words((__force u32)iph->saddr,
					    (__force u32)iph->daddr,
					    *(const u32 *)(iph + 1), wl.seed),
			  true);
}

/*
 * The switch sends translated downloads to the CPU with the router's source MAC.
 * Use the bridge when the rule did not identify a Wi-Fi interface.
 */
static unsigned int wl_down(void *priv, struct sk_buff *skb,
			    const struct nf_hook_state *state)
{
	struct net_device *br, *to;
	const struct ethhdr *eth;

	if (skb->protocol != htons(ETH_P_IP) || !skb_vlan_tag_present(skb) ||
	    skb_shared(skb))
		return NF_ACCEPT;
	wl_set_hash(skb);
	br = READ_ONCE(wl.br);
	if (!br || skb->vlan_proto != htons(ETH_P_8021Q) ||
	    skb_vlan_tag_get_id(skb) != wl.vid)
		return NF_ACCEPT;
	eth = eth_hdr(skb);
	if (wifi_upload && ether_addr_equal(eth->h_dest, br->dev_addr))
		return wl_return(skb, br);
	if (!ether_addr_equal(eth->h_source, br->dev_addr) ||
	    ether_addr_equal(eth->h_dest, br->dev_addr) ||
	    is_multicast_ether_addr(eth->h_dest))
		return NF_ACCEPT;

	__vlan_hwaccel_clear_tag(skb);
	atomic_long_inc(&wl.n_down);
	if (wifi_upload)
		wl_check_ack(skb);
	to = wl_destination(br, eth_hdr(skb)->h_dest);
	if (to != br)
		atomic_long_inc(&wl.n_direct);
	skb_push(skb, ETH_HLEN);
	skb->dev = to;
	skb_forward_csum(skb);
	skb_clear_tstamp(skb);
	dev_queue_xmit(skb);
	return NF_STOLEN;
}

static int wl_match_lower(struct net_device *lower, struct netdev_nested_priv *p)
{
	if (!is_vlan_dev(lower) || vlan_dev_real_dev(lower) != sw.dev ||
	    READ_ONCE(lower->reg_state) != NETREG_REGISTERED)
		return 0;
	p->data = lower;
	return 1;
}

/* Stop direct delivery before dropping the port reference. Holds wl.lock. */
static void wl_port_del(struct net_device *dev)
{
	int i;

	for (i = 0; i < WL_PORTS; i++) {
		struct net_device *port = wl.port[i];

		if (!port || (dev && port != dev))
			continue;
		WRITE_ONCE(wl.port[i], NULL);
		if (wl.up[i].dev)
			nf_unregister_net_hook(&init_net, &wl.up[i]);
		synchronize_net();
		wl.up[i].dev = NULL;
		dev_put(port);
	}
}

/* Forget the bridge. The caller holds wl.lock. */
static void wl_unbind(void)
{
	if (!wl.br)
		return;
	wl_port_del(NULL);
	nf_unregister_net_hook(&init_net, &wl.down);
	synchronize_net();		/* no hook uses the devices any more */
	WRITE_ONCE(wl.vid, 0);
	dev_put(wl.lan);
	dev_put(wl.br);
	WRITE_ONCE(wl.br, NULL);
	wl.lan = NULL;
}

/* Is @br the LAN bridge with a port on the switch? Holds wl.lock. */
static bool wl_bind(struct net_device *br)
{
	struct netdev_nested_priv p = {};

	if (wl.br)
		return wl.br == br;	/* only one LAN is supported */
	if (!netif_is_bridge_master(br) || READ_ONCE(br->reg_state) != NETREG_REGISTERED)
		return false;
	rcu_read_lock();
	netdev_walk_all_lower_dev_rcu(br, wl_match_lower, &p);
	if (p.data)
		dev_hold(p.data);
	rcu_read_unlock();
	if (!p.data)
		return false;

	wl.lan = p.data;
	WRITE_ONCE(wl.vid, vlan_dev_vlan_id(wl.lan));
	dev_hold(br);
	WRITE_ONCE(wl.br, br);
	wl.down = (struct nf_hook_ops){
		.hook = wl_down, .dev = sw.dev, .pf = NFPROTO_NETDEV,
		.hooknum = NF_NETDEV_INGRESS, .priority = -100,
	};
	if (nf_register_net_hook(&init_net, &wl.down)) {
		WRITE_ONCE(wl.br, NULL);
		WRITE_ONCE(wl.vid, 0);
		dev_put(wl.lan);
		wl.lan = NULL;
		dev_put(br);
		return false;
	}
	pr_info("ar8327-hnat: Wi-Fi downloads for %s through %s\n",
		br->name, wl.lan->name);
	return true;
}

/*
 * Is @dev the way to Wi-Fi clients of the LAN? The kernel names the interface itself
 * if it is part of the flowtable, otherwise the bridge above it.
 */
static bool wl_dev(struct net_device *dev)
{
	struct net_device *br;
	bool ok;

	if (!dev || dev == sw.dev || READ_ONCE(dev->reg_state) != NETREG_REGISTERED)
		return false;
	if (netif_is_bridge_master(dev))
		return wl_bind(dev);
	if (is_vlan_dev(dev) && vlan_dev_real_dev(dev) == sw.dev)
		return false;

	rcu_read_lock();
	br = netdev_master_upper_dev_get_rcu(dev);
	dev_hold(br);
	rcu_read_unlock();
	ok = br && wl_bind(br);
	dev_put(br);
	return ok;
}

static int wl_show(struct seq_file *s, void *unused)
{
	struct ar8327_hnat *h = sw.h;
	int slots, i, n = 0;

	mutex_lock(&h->lock);
	slots = bitmap_weight(h->upload_used, HNAT_UPLOAD_SLOTS);
	for (i = 0; i < HNAT_NAPT_ENTRIES; i++)
		if (h->by_index[i] && h->by_index[i]->host->port == HNAT_CPU_PORT)
			n++;
	mutex_unlock(&h->lock);
	mutex_lock(&wl.lock);
	seq_printf(s, "bridge: %s\nswitch port: %s\ninterfaces:",
		   wl.br ? wl.br->name : "none", wl.lan ? wl.lan->name : "none");
	for (i = 0; i < WL_PORTS; i++)
		if (wl.port[i])
			seq_printf(s, " %s", wl.port[i]->name);
	seq_putc(s, '\n');
	mutex_unlock(&wl.lock);
	seq_printf(s, "connections: %d\ndownload packets: %ld\ndirect packets: %ld\n",
		   n, atomic_long_read(&wl.n_down), atomic_long_read(&wl.n_direct));
	if (wifi_upload) {
		static const char * const reason[WL_SKIP_COUNT] = {
			"device", "protocol", "GSO", "MTU or checksum",
			"destination", "no rule", "bridge", "probe"
		};
		static const char * const states[] = {
			"ready", "waiting", "active", "unconfirmed", "returned"
		};

		spin_lock_bh(&probe.lock);
		if (probe.state == WL_WAIT && time_after_eq(jiffies, probe.deadline))
			WRITE_ONCE(probe.state, WL_FAILED);
		spin_unlock_bh(&probe.lock);
		seq_printf(s, "upload rules: %d\nsubmitted bytes: %lu\n", slots,
			   atomic_long_read(&wl.bytes_up));
		seq_printf(s, "upload state: %s\nsubmitted packets: %ld\nreturned packets: %ld\n",
			   states[READ_ONCE(probe.state)], atomic_long_read(&wl.n_up),
			   atomic_long_read(&wl.n_back));
		seq_printf(s, "submitted GRO bytes: %lu\n", atomic_long_read(&wl.batch_bytes));
		for (i = 0; i < WL_SKIP_COUNT; i++)
			seq_printf(s, "skipped %s bytes: %lu\n", reason[i],
				   atomic_long_read(&wl.skipped[i]));
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(wl);

/* ---- registers ---- */

static void sw_page(u32 reg)
{
	/* ten bits: the ACL and router tables need address bit 18 */
	sw.bus->write(sw.bus, 0x18, 0, (reg >> 9) & 0x3ff);
	udelay(5);
}

/* The bus must not be interrupted, see OpenWrt's "make reg access atomic" */
static u32 sw_read(void *ctx, u32 reg)
{
	int phy = 0x10 | ((reg >> 6) & 7), r = (reg >> 1) & 0x1e;
	unsigned long flags;
	u16 lo, hi;

	mutex_lock(&sw.bus->mdio_lock);
	local_irq_save(flags);
	sw_page(reg);
	lo = sw.bus->read(sw.bus, phy, r);
	hi = sw.bus->read(sw.bus, phy, r + 1);
	local_irq_restore(flags);
	mutex_unlock(&sw.bus->mdio_lock);
	return (u32)hi << 16 | lo;
}

static void sw_write(void *ctx, u32 reg, u32 val)
{
	int phy = 0x10 | ((reg >> 6) & 7), r = (reg >> 1) & 0x1e;
	unsigned long flags;

	mutex_lock(&sw.bus->mdio_lock);
	local_irq_save(flags);
	sw_page(reg);
	sw.bus->write(sw.bus, phy, r, val & 0xffff);
	sw.bus->write(sw.bus, phy, r + 1, val >> 16);
	local_irq_restore(flags);
	mutex_unlock(&sw.bus->mdio_lock);
}

/* Last value written to each register by the core, in 16-bit halves */
static DEFINE_XARRAY(sw_shadow);

static void sw_core_write(void *ctx, u32 reg, u32 val)
{
	sw_write(ctx, reg, val);
	if (reg >= HNAT_REG_TBL_CMD && reg <= HNAT_REG_TBL_DATA(7))
		return;		/* the table engine changes these itself */
	xa_store(&sw_shadow, reg / 2, xa_mk_value(val & 0xffff), GFP_KERNEL);
	xa_store(&sw_shadow, reg / 2 + 1, xa_mk_value(val >> 16), GFP_KERNEL);
}

/*
 * Read everything back. Shows registers that are missing or work differently in
 * the real chip. Contents that can be addresses are not printed.
 */
static int sw_verify_show(struct seq_file *s, void *unused)
{
	unsigned int checked = 0, wrong = 0;
	unsigned long idx;
	void *lo, *hi;

	mutex_lock(&sw.h->lock);
	xa_for_each(&sw_shadow, idx, lo) {
		u32 reg = idx * 2, want, got;

		if (idx & 1)
			continue;
		hi = xa_load(&sw_shadow, idx + 1);
		if (!hi)
			continue;
		want = xa_to_value(hi) << 16 | xa_to_value(lo);
		got = sw_read(NULL, reg);
		checked++;
		if (got == want || ++wrong > 60)
			continue;
		if ((reg < 0x1000 && (reg & ~4) != 0x470) ||
		    (reg >= 0x59000 && reg < 0x5a900))
			seq_printf(s, "%05x wrote %08x reads %08x\n", reg, want,
				   got);
		else
			seq_printf(s, "%05x reads %s\n", reg,
				   got ? "something else" : "zero");
	}
	mutex_unlock(&sw.h->lock);
	seq_printf(s, "registers checked: %u\nregisters wrong: %u\n", checked,
		   wrong);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(sw_verify);

static int sw_wait(u32 reg)
{
	int i;

	for (i = 0; i < 1000; i++) {
		if (!(sw_read(NULL, reg) & SW_BUSY))
			return 0;
		usleep_range(20, 40);
	}
	return -ETIMEDOUT;
}

/* ---- lookups in the switch ---- */

static u32 sw_vlan_ports(void *ctx, u16 vid, u32 *tagged)
{
	u32 val, ports = 0;
	int port;

	*tagged = 0;
	if (sw_wait(SW_REG_VTU_FUNC1))
		return 0;
	sw_write(NULL, SW_REG_VTU_FUNC1,
		 SW_BUSY | FIELD_PREP(SW_VTU1_VID, vid) | SW_VTU_GET_ONE);
	if (sw_wait(SW_REG_VTU_FUNC1))
		return 0;
	val = sw_read(NULL, SW_REG_VTU_FUNC0);
	if (!(val & SW_VTU0_VALID) || SW_VTU0_MODE(val, 0) != MODE_TAG)
		return 0;

	for (port = 1; port < 7; port++) {
		switch (SW_VTU0_MODE(val, port)) {
		case MODE_KEEP:
			return 0;	/* VLANs are not in use */
		case MODE_TAG:
			*tagged |= BIT(port);
			fallthrough;
		case MODE_UNTAG:
			ports |= BIT(port);
		}
	}
	return ports;
}

static int sw_find_port(void *ctx, const u8 *mac, u16 vid)
{
	u32 want0 = get_unaligned_be32(mac + 2), val0, val1, val2;
	u16 want1 = get_unaligned_be16(mac);

	if (sw_wait(SW_REG_ATU_FUNC))
		return -EBUSY;
	sw_write(NULL, SW_REG_ATU_DATA(0), want0);
	sw_write(NULL, SW_REG_ATU_DATA(1), want1);
	sw_write(NULL, SW_REG_ATU_DATA(2), FIELD_PREP(SW_ATU2_VID, vid));
	sw_write(NULL, SW_REG_ATU_FUNC, SW_BUSY | SW_ATU_SEARCH);
	if (sw_wait(SW_REG_ATU_FUNC))
		return -EBUSY;

	/* the switch driver may use the same registers: check the answer */
	val0 = sw_read(NULL, SW_REG_ATU_DATA(0));
	val1 = sw_read(NULL, SW_REG_ATU_DATA(1));
	val2 = sw_read(NULL, SW_REG_ATU_DATA(2));
	if (!(val2 & SW_ATU2_STATUS) || val0 != want0 ||
	    (val1 & 0xffff) != want1 || !(val1 & SW_ATU1_PORTS) ||
	    (FIELD_GET(SW_ATU1_PORTS, val1) & BIT(HNAT_CPU_PORT)))
		/* A client learned on port 0 or unknown to the switch needs the hook. */
		return wifi && vid == READ_ONCE(wl.vid) ? HNAT_CPU_PORT : -ENOENT;
	return __ffs(FIELD_GET(SW_ATU1_PORTS, val1));
}

/* The VLAN device itself or the bridge it belongs to holds the address */
static u32 sw_lan_mask(void *ctx, struct net_device *ndev, u16 vid, u32 ip)
{
	const struct in_ifaddr *ifa;
	struct net_device *vdev, *upper;
	struct in_device *in_dev;
	u32 mask = 0;

	rcu_read_lock();
	vdev = __vlan_find_dev_deep_rcu(ndev, htons(ETH_P_8021Q), vid);
	if (!vdev)
		goto out;
	upper = netdev_master_upper_dev_get_rcu(vdev);
	if (upper && netif_is_bridge_master(upper))
		vdev = upper;
	in_dev = __in_dev_get_rcu(vdev);
	if (!in_dev)
		goto out;
	in_dev_for_each_ifa_rcu(ifa, in_dev) {
		if (inet_ifa_match(htonl(ip), ifa)) {
			mask = ntohl(ifa->ifa_mask);
			break;
		}
	}
out:
	rcu_read_unlock();
	return mask;
}

static struct ar8327_hnat_ops sw_ops __ro_after_init = {
	.read = sw_read,
	.write = sw_core_write,
	.vlan_ports = sw_vlan_ports,
	.find_port = sw_find_port,
	.lan_mask = sw_lan_mask,
};

/*
 * Linux 6.12.112 fills in the VLAN of a flowtable rule but does not mark the key
 * as used (6.18.68 does). The offset is only set for keys that are filled in.
 */
static void sw_fix_keys(struct flow_dissector *d)
{
	if (d->offset[FLOW_DISSECTOR_KEY_VLAN])
		d->used_keys |= BIT_ULL(FLOW_DISSECTOR_KEY_VLAN);
	if (d->offset[FLOW_DISSECTOR_KEY_CVLAN])
		d->used_keys |= BIT_ULL(FLOW_DISSECTOR_KEY_CVLAN);
}

/*
 * Rules of Wi-Fi clients name the Wi-Fi interface or the bridge. Describe them like
 * those of a wired client: eth0 with the VLAN and the MAC of the LAN. The kernel
 * releases the interface in the redirect action later, so that has to be put back.
 */
static int sw_replace(struct flow_cls_offload *f, void *cb_priv)
{
	struct flow_rule *rule = f->rule;
	struct nf_flow_key *key = rule->match.key, *mask = rule->match.mask;
	struct flow_dissector *d = rule->match.dissector;
	struct flow_action_entry *act, *redirect = NULL;
	unsigned int n = rule->action.num_entries;
	struct net_device *out = NULL;
	int i, err;

	sw_fix_keys(d);
	if (!wifi || !d->offset[FLOW_DISSECTOR_KEY_IPV4_ADDRS])
		return hnat_block_cb(TC_SETUP_CLSFLOWER, f, cb_priv);

	/* Both halves are needed to install a download, even for software uploads. */
	mutex_lock(&wl.lock);
	if (key->meta.ingress_ifindex != sw.dev->ifindex) {
		struct net_device *in;

		in = dev_get_by_index(&init_net, key->meta.ingress_ifindex);
		if (wl_dev(in)) {
			key->meta.ingress_ifindex = sw.dev->ifindex;
			d->offset[FLOW_DISSECTOR_KEY_VLAN] =
				offsetof(struct nf_flow_key, vlan);
			d->used_keys |= BIT_ULL(FLOW_DISSECTOR_KEY_VLAN);
			key->vlan.vlan_id = wl.vid;
			mask->vlan.vlan_id = VLAN_VID_MASK;
			key->vlan.vlan_tpid = htons(ETH_P_8021Q);
			mask->vlan.vlan_tpid = htons(0xffff);
		}
		dev_put(in);
	}

	flow_action_for_each(i, act, &rule->action)
		if (act->id == FLOW_ACTION_REDIRECT)
			redirect = act;
	/* the kernel allocates room for 16 actions and uses at most 14 */
	if (redirect && redirect->dev != sw.dev && n < 16 &&
	    wl_dev(redirect->dev)) {
		const u8 *mac = wl.br->dev_addr;

		/* packed like flow_offload_eth_src() does it */
		flow_action_for_each(i, act, &rule->action) {
			u16 half;

			if (act->id != FLOW_ACTION_MANGLE ||
			    act->mangle.htype != FLOW_ACT_MANGLE_HDR_TYPE_ETH)
				continue;
			if (act->mangle.offset == 4 &&
			    act->mangle.mask == 0x0000ffff) {
				memcpy(&half, mac, 2);
				act->mangle.val = (u32)half << 16;
			} else if (act->mangle.offset == 8) {
				memcpy(&act->mangle.val, mac + 2, 4);
			}
		}
		wl_port_add(redirect->dev);
		out = redirect->dev;
		redirect->dev = sw.dev;
		act = &rule->action.entries[n];
		act->id = FLOW_ACTION_VLAN_PUSH;
		act->vlan.vid = wl.vid;
		act->vlan.proto = htons(ETH_P_8021Q);
		rule->action.num_entries = n + 1;
	}

	err = hnat_block_cb(TC_SETUP_CLSFLOWER, f, cb_priv);
	mutex_unlock(&wl.lock);

	if (out) {
		redirect->dev = out;
		rule->action.num_entries = n;
	}
	return err;
}

static int sw_block_cb(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	struct flow_cls_offload *f = type_data;

	if (type == TC_SETUP_CLSFLOWER && f->command == FLOW_CLS_REPLACE)
		return sw_replace(f, cb_priv);
	return hnat_block_cb(type, type_data, cb_priv);
}

/* ---- flowtable binding, called with the kernel's indirect block lock ---- */

static int sw_bind(struct net_device *ndev, struct Qdisc *sch, void *priv,
		   enum tc_setup_type type, void *type_data, void *data,
		   void (*cleanup)(struct flow_block_cb *block_cb))
{
	struct flow_block_offload *bo = type_data;
	struct ar8327_hnat *h = priv;
	struct flow_block_cb *block_cb;

	if (type != TC_SETUP_FT || ndev != sw.dev ||
	    bo->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	bo->driver_block_list = &hnat_block_cb_list;
	/*
	 * If the flowtable is older than this module, the kernel repeats the
	 * binding while the module registers, and without a block.
	 */
	block_cb = bo->block ? flow_block_cb_lookup(bo->block, sw_block_cb, h) :
			       NULL;

	switch (bo->command) {
	case FLOW_BLOCK_BIND:
		if (block_cb)
			return -EBUSY;
		block_cb = flow_indr_block_cb_alloc(sw_block_cb, h, h,
						    hnat_block_release, bo,
						    ndev, sch, data, h, cleanup);
		if (IS_ERR(block_cb))
			return PTR_ERR(block_cb);
		mutex_lock(&h->lock);
		kref_get(&h->ref);
		h->dev = ndev;
		h->users++;
		mutex_unlock(&h->lock);
		flow_block_cb_add(block_cb, bo);
		list_add_tail(&block_cb->driver_list, &hnat_block_cb_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		if (!block_cb)
			return -ENOENT;
		flow_indr_block_cb_remove(block_cb, bo);
		list_del(&block_cb->driver_list);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/*
 * OpenWrt takes the interface down before it configures the switch again. Give
 * the switch back by then, whatever it writes must not be overwritten later.
 */
static int sw_netdev_event(struct notifier_block *nb, unsigned long event,
			   void *ptr)
{
	struct net_device *ndev = netdev_notifier_info_to_dev(ptr);

	if (event == NETDEV_UNREGISTER &&
	    (ndev == READ_ONCE(wl.br) || ndev == READ_ONCE(wl.lan))) {
		mutex_lock(&wl.lock);
		ar8327_hnat_suspend(sw.h);
		wl_unbind();
		ar8327_hnat_resume(sw.h);
		mutex_unlock(&wl.lock);
	} else if (event == NETDEV_UNREGISTER ||
		   (event == NETDEV_CHANGEUPPER &&
		    !((struct netdev_notifier_changeupper_info *)ptr)->linking)) {
		mutex_lock(&wl.lock);
		wl_port_del(ndev);
		mutex_unlock(&wl.lock);
	}
	if (ndev != sw.dev)
		return NOTIFY_DONE;
	if (event == NETDEV_GOING_DOWN)
		ar8327_hnat_suspend(sw.h);
	else if (event == NETDEV_UP)
		ar8327_hnat_resume(sw.h);
	return NOTIFY_DONE;
}

static struct notifier_block sw_nb = { .notifier_call = sw_netdev_event };

/* ---- module ---- */

static struct mii_bus *sw_get_bus(void)
{
	struct device_node *np, *parent;
	struct mii_bus *b;

	if (*bus)
		return mdio_find_bus(bus);
	np = of_find_node_with_property(NULL, "qca,ar8327-initvals");
	parent = of_get_parent(np);
	b = parent ? of_mdio_find_bus(parent) : NULL;
	of_node_put(parent);
	of_node_put(np);
	return b;
}

static int __init sw_init(void)
{
	int err = -ENODEV;
	u32 id;

	sw_ops.cpu_clients = wifi;
	sw_ops.cpu_upload = wifi && wifi_upload;
	wl.seed = get_random_u32();
	sw.bus = sw_get_bus();
	if (!sw.bus) {
		pr_err("ar8327-hnat: no switch found\n");
		return -ENODEV;
	}
	sw.dev = dev_get_by_name(&init_net, dev);
	if (!sw.dev) {
		pr_err("ar8327-hnat: no interface %s\n", dev);
		goto put_bus;
	}
	id = sw_read(NULL, SW_REG_ID);
	if (FIELD_GET(SW_ID_CHIP, id) != SW_ID_AR8337) {
		pr_err("ar8327-hnat: unknown switch, id %#x\n", id);
		goto put_dev;
	}
	if (sw.dev->netdev_ops->ndo_setup_tc) {
		pr_err("ar8327-hnat: %s has its own offload\n", dev);
		err = -EBUSY;
		goto put_dev;
	}
	sw.h = ar8327_hnat_create(&sw_ops, NULL, "module");
	if (!sw.h) {
		err = -ENOMEM;
		goto put_dev;
	}
	debugfs_create_file("verify", 0400, sw.h->debugfs, NULL, &sw_verify_fops);
	debugfs_create_file("wifi", 0400, sw.h->debugfs, NULL, &wl_fops);
	err = register_netdevice_notifier(&sw_nb);
	if (err)
		goto destroy;
	err = flow_indr_dev_register(sw_bind, sw.h);
	if (err)
		goto unregister;
	pr_info("ar8327-hnat: hardware NAT ready on %s, switch id %#x\n", dev, id);
	return 0;

unregister:
	unregister_netdevice_notifier(&sw_nb);
destroy:
	ar8327_hnat_destroy(sw.h);
	xa_destroy(&sw_shadow);
put_dev:
	dev_put(sw.dev);
put_bus:
	put_device(&sw.bus->dev);
	return err;
}

static void __exit sw_exit(void)
{
	/* removes all flows and unbinds the flowtable before it returns */
	flow_indr_dev_unregister(sw_bind, sw.h, hnat_block_release);
	unregister_netdevice_notifier(&sw_nb);
	/* packets that were translated before may still be queued */
	msleep(50);
	mutex_lock(&wl.lock);
	wl_unbind();
	mutex_unlock(&wl.lock);
	ar8327_hnat_destroy(sw.h);
	xa_destroy(&sw_shadow);
	dev_put(sw.dev);
	put_device(&sw.bus->dev);
	pr_info("ar8327-hnat: removed\n");
}

module_init(sw_init);
module_exit(sw_exit);
MODULE_DESCRIPTION("AR8337/QCA8337 hardware NAT");
MODULE_LICENSE("GPL");
