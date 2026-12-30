// SPDX-License-Identifier: GPL-2.0-only
/*
 * AR8337/QCA8337 hardware NAT as a loadable module for an unmodified OpenWrt
 *
 * Runs the offload core of the patch series without changing the kernel, the
 * switch driver or the Ethernet driver:
 *  - the switch registers are reached over the MDIO bus of the switch, with the
 *    same locking as the switch driver
 *  - VLAN members and MAC addresses are looked up in the switch itself
 *  - the flowtable reaches the module through the indirect offload hook, which
 *    the kernel uses for interfaces without ndo_setup_tc
 * Nothing is written to flash. Unloading restores the switch registers.
 */
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/inetdevice.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/phy.h>
#include <linux/xarray.h>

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

enum { MODE_KEEP, MODE_UNTAG, MODE_TAG, MODE_NONE };

static char *dev = "eth0";
module_param(dev, charp, 0444);
MODULE_PARM_DESC(dev, "Ethernet interface on switch port 0");
static char *bus = "";
module_param(bus, charp, 0444);
MODULE_PARM_DESC(bus, "MDIO bus of the switch, empty to use the device tree");

static struct {
	struct net_device *dev;
	struct mii_bus *bus;
	struct ar8327_hnat *h;
} sw;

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
	    (val1 & 0xffff) != want1 || !(val1 & SW_ATU1_PORTS))
		return -ENOENT;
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

static const struct ar8327_hnat_ops sw_ops = {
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
static int sw_block_cb(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	struct flow_cls_offload *f = type_data;

	if (type == TC_SETUP_CLSFLOWER && f->command == FLOW_CLS_REPLACE) {
		struct flow_dissector *d = f->rule->match.dissector;

		if (d->offset[FLOW_DISSECTOR_KEY_VLAN])
			d->used_keys |= BIT_ULL(FLOW_DISSECTOR_KEY_VLAN);
		if (d->offset[FLOW_DISSECTOR_KEY_CVLAN])
			d->used_keys |= BIT_ULL(FLOW_DISSECTOR_KEY_CVLAN);
	}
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
	if (netdev_notifier_info_to_dev(ptr) != sw.dev)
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
