/*
 * raphael (Redmi K20 Pro / Mi 9T Pro, SM8150) Camera Stage C1a hardware probe.
 *
 * Brings up the power rails (RPMh ARC mmcx.lvl + VRM regulators), clocks
 * (GCC camera AHB/XO/AXI + CAMCC titan_top_gdsc, slow_ahb, cci_0, mclk0 at
 * 19.2 MHz), TLMM GPIOs (viodd/vdig load switches, MCLK0, CCI0 I2C, reset),
 * and polls QCOM CCI0 Master 0 (100 kHz Standard Mode) to probe the rear
 * primary Sony IMX586 sensor (reg 0x0016 -> 0x0586) and EEPROM/bus devices.
 *
 * Strictly gated by boot-arg raphael_cam=1 and sweet_board_raphael(); on
 * any other boot or board it maps nothing and touches zero registers.
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_SWEET)

#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/raphael_cam.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>

#include "sweet_board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern void IOSleep(unsigned int milliseconds);
extern void IODelay(unsigned int microseconds);

#define CAM_CMD_DB_PA           0x85f20000UL
#define CAM_CMD_DB_SIZE         0x20000UL
#define CAM_RSC_DRV2_PA         0x18220000UL
#define CAM_RSC_SIZE            0x10000UL
#define CAM_GCC_PA              0x00100000UL
#define CAM_GCC_SIZE            0x10000UL
#define CAM_CC_PA               0x0ad00000UL
#define CAM_CC_SIZE             0x10000UL
#define CAM_TLMM_EAST_PA        0x03500000UL
#define CAM_TLMM_NORTH_PA       0x03900000UL
#define CAM_TLMM_PAGE_SIZE      0x1000UL
#define CAM_CCI0_PA             0x0ac4a000UL
#define CAM_CCI0_SIZE           0x1000UL

/* RPMh RSC (qcom,rpmh-rsc, drv-2) offsets, matching hakios.wifi.c */
#define RSC_TCS(n)              (0xd00u + 672u * (n))
#define TCS_CONTROL             0x14u
#define TCS_STATUS              0x18u
#define TCS_ENABLED             0x1cu
#define TCS_COMMAND(c)          (0x30u + 20u * (c))

#define VRM_REG_VOLTAGE         0x0u
#define VRM_REG_ENABLE          0x4u
#define VRM_REG_MODE            0x8u

/* SM8150 GCC camera clocks */
#define GCC_CAMERA_AHB_CBCR     0xb008u
#define GCC_CAMERA_HF_AXI_CBCR  0xb030u
#define GCC_CAMERA_SF_AXI_CBCR  0xb034u
#define GCC_CAMERA_XO_CBCR      0xb044u

/* SM8150 CAMCC clocks & titan_top_gdsc */
#define CAM_CC_MCLK0_CMD_RCGR   0x5004u
#define CAM_CC_MCLK0_CBCR       0x501cu
#define CAM_CC_SLOW_AHB_RCGR    0x7058u
#define CAM_CC_CCI_0_CMD_RCGR   0xc108u
#define CAM_CC_CCI_0_CBCR       0xc120u
#define CAM_CC_CPAS_AHB_CBCR    0xc168u
#define CAM_CC_CAMNOC_AXI_RCGR  0xc170u
#define CAM_CC_CAMNOC_AXI_CBCR  0xc18cu
#define CAM_CC_CAMNOC_DCD_XO_CBCR 0xc194u
#define CAM_CC_TITAN_TOP_GDSCR  0xc1bcu
#define CAM_CC_TITAN_TOP_CFG    0xc1c0u
#define CAM_CC_CORE_AHB_CBCR    0xc1c8u
#define CAM_CC_GDSC_CLK_CBCR    0xc1e4u

/* QCOM CCI registers (drivers/i2c/busses/i2c-qcom-cci.c) */
#define CCI_HW_VERSION          0x000u
#define CCI_RESET_CMD           0x004u
#define CCI_RESET_CMD_MASK      0x0f73f3f7u
#define CCI_RESET_CMD_M0_MASK   0x000003f1u
#define CCI_QUEUE_START         0x008u
#define CCI_HALT_REQ            0x034u
#define CCI_I2C_M0_SCL_CTL      0x100u
#define CCI_I2C_M0_SDA_CTL_0    0x104u
#define CCI_I2C_M0_SDA_CTL_1    0x108u
#define CCI_I2C_M0_SDA_CTL_2    0x10cu
#define CCI_I2C_M0_MISC_CTL     0x110u
#define CCI_I2C_M0_READ_DATA    0x118u
#define CCI_I2C_M0_READ_LVL     0x11cu
#define CCI_I2C_M0_Qn_EXEC(q)   (0x300u + 0x100u * (q))
#define CCI_I2C_M0_Qn_CUR(q)    (0x304u + 0x100u * (q))
#define CCI_I2C_M0_Qn_LOAD(q)   (0x310u + 0x100u * (q))
#define CCI_IRQ_GLOBAL_CLR      0xc00u
#define CCI_IRQ_MASK_0          0xc04u
#define CCI_IRQ_CLEAR_0         0xc08u
#define CCI_IRQ_STATUS_0        0xc0cu

#define CCI_IRQ_M0_RD_DONE      (1u << 0)
#define CCI_IRQ_M0_Q0_REPORT    (1u << 4)
#define CCI_IRQ_M0_Q1_REPORT    (1u << 8)
#define CCI_IRQ_RST_DONE_ACK    (1u << 24)
#define CCI_IRQ_M0_HALT_ACK     (1u << 25)
#define CCI_IRQ_M0_NACK_ERR     ((1u << 27) | (1u << 28))
#define CCI_IRQ_M0_ERROR        0x18000ee6u

#define CCI_CMD_SET_PARAM       1u
#define CCI_CMD_REPORT          8u
#define CCI_CMD_WRITE           9u
#define CCI_CMD_READ            10u
#define CCI_REPORT_IRQ_EN       (1u << 8)

struct cam_cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};

struct cam_cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct cam_cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};

struct cam_cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

static uint32_t __attribute__((noinline))
cam_rd(vm_offset_t addr)
{
	uint32_t v;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (v) : "r" (addr) : "memory");
	return v;
}

static void __attribute__((noinline))
cam_wr(vm_offset_t addr, uint32_t v)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (v), "r" (addr) : "memory");
}

static bool
cam_id_matches(const char id[8], const char *prefix)
{
	size_t n = strlen(prefix);

	if (n > 8) {
		n = 8;
	}
	return memcmp(id, prefix, n) == 0;
}

static const struct cam_cmd_db_entry *
cam_cmd_db_find(const struct cam_cmd_db_header *db, const char *name, uint16_t *slave_id_out,
    const uint8_t **data_out)
{
	char target[8] = { 0 };
	uint32_t db_bytes = (uint32_t)(CAM_CMD_DB_SIZE - __offsetof(struct cam_cmd_db_header, data));

	size_t namelen = strlen(name);
	if (namelen > sizeof(target)) {
		namelen = sizeof(target);
	}
	memcpy(target, name, namelen);
	for (unsigned s = 0; s < 8; s++) {
		const struct cam_cmd_db_slave *sl = &db->slave[s];
		const struct cam_cmd_db_entry *ents;

		if (sl->id == 0 || sl->count > 512 ||
		    (uint32_t)sl->header_offset + (uint32_t)sl->count * sizeof(*ents) > db_bytes) {
			continue;
		}
		ents = (const struct cam_cmd_db_entry *)(db->data + sl->header_offset);
		for (unsigned i = 0; i < sl->count; i++) {
			if (memcmp(ents[i].id, target, sizeof(target)) == 0) {
				if (slave_id_out != NULL) {
					*slave_id_out = sl->id;
				}
				if (data_out != NULL) {
					uint32_t start = (uint32_t)sl->data_offset + ents[i].offset;

					if (ents[i].length > 0 && start <= db_bytes && ents[i].length <= db_bytes - start) {
						*data_out = db->data + start;
					} else {
						*data_out = NULL;
					}
				}
				return &ents[i];
			}
		}
	}
	return NULL;
}

static void
cam_cmd_db_dump_interesting(const struct cam_cmd_db_header *db)
{
	static const char *const prefixes[] = { "mmcx", "smpa5", "ldoa17", "smpc8", "ldoc3", "bob" };
	uint32_t db_bytes = (uint32_t)(CAM_CMD_DB_SIZE - __offsetof(struct cam_cmd_db_header, data));

	for (unsigned s = 0; s < 8; s++) {
		const struct cam_cmd_db_slave *sl = &db->slave[s];
		const struct cam_cmd_db_entry *ents;

		if (sl->id == 0 || sl->count > 512 ||
		    (uint32_t)sl->header_offset + (uint32_t)sl->count * sizeof(*ents) > db_bytes) {
			continue;
		}
		ents = (const struct cam_cmd_db_entry *)(db->data + sl->header_offset);
		for (unsigned i = 0; i < sl->count; i++) {
			for (unsigned p = 0; p < sizeof(prefixes) / sizeof(prefixes[0]); p++) {
				if (cam_id_matches(ents[i].id, prefixes[p])) {
					printf("CAM: cmd-db slave %#x id=\"%.8s\" addr=%#x len=%u\n",
					    (unsigned)sl->id, ents[i].id, (unsigned)ents[i].address, (unsigned)ents[i].length);
					break;
				}
			}
		}
	}
}

static bool
cam_rpmh_write(vm_offset_t rsc_base, const uint32_t *addrs, const uint32_t *vals, unsigned count)
{
	vm_offset_t tcs;
	uint32_t irq, done = 0;

	if (rsc_base == 0 || count == 0 || count > 16) {
		return false;
	}
	uint32_t all = (1u << count) - 1u;

	tcs = rsc_base + RSC_TCS(1);
	if (cam_rd(tcs + TCS_STATUS) == 0) {
		printf("CAM: RPMh TCS1 busy/not idle (status=0)\n");
		return false;
	}
	irq = cam_rd(rsc_base + RSC_TCS(0));
	cam_wr(tcs + TCS_CONTROL, cam_rd(tcs + TCS_CONTROL) & ~(1u << 24));
	cam_wr(tcs + TCS_CONTROL, cam_rd(tcs + TCS_CONTROL) & ~(1u << 16));
	cam_wr(rsc_base + RSC_TCS(0) + 8u, 2u);
	for (unsigned i = 0; i < count; i++) {
		cam_wr(tcs + TCS_COMMAND(i), 0x10108u);
		cam_wr(tcs + TCS_COMMAND(i) + 4u, addrs[i]);
		cam_wr(tcs + TCS_COMMAND(i) + 8u, vals[i]);
	}
	cam_wr(tcs + 0x10u, all);
	cam_wr(tcs + TCS_ENABLED, all);
	cam_wr(rsc_base + RSC_TCS(0), irq | 2u);
	__asm__ volatile ("dsb sy" : : : "memory");
	cam_wr(tcs + TCS_CONTROL, 1u << 16);
	cam_wr(tcs + TCS_CONTROL, (1u << 16) | (1u << 24));
	for (unsigned n = 0; n < 2000 && !done; n++) {
		done = cam_rd(rsc_base + RSC_TCS(0) + 4u) & 2u;
		if (!done) {
			IODelay(100);
		}
	}
	printf("CAM: RPMh TCS1 %u cmds %s (st0=%#x stN=%#x)\n", count, done ? "OK" : "TIMEOUT",
	    (unsigned)cam_rd(tcs + TCS_COMMAND(0) + 12u),
	    (unsigned)cam_rd(tcs + TCS_COMMAND(count - 1u) + 12u));
	cam_wr(tcs + TCS_CONTROL, cam_rd(tcs + TCS_CONTROL) & ~(1u << 24));
	cam_wr(tcs + TCS_CONTROL, cam_rd(tcs + TCS_CONTROL) & ~(1u << 16));
	cam_wr(tcs + TCS_ENABLED, 0u);
	cam_wr(tcs + 0x10u, 0u);
	cam_wr(rsc_base + RSC_TCS(0) + 8u, 2u);
	cam_wr(rsc_base + RSC_TCS(0), irq);
	return done != 0;
}

static bool
cam_power_rails(void)
{
	const struct cam_cmd_db_header *db;
	vm_offset_t rsc_base;
	const struct cam_cmd_db_entry *e;
	const uint8_t *data = NULL;
	uint32_t addrs[16], vals[16];
	unsigned n = 0;

	db = (const struct cam_cmd_db_header *)ml_io_map_wcomb(CAM_CMD_DB_PA, CAM_CMD_DB_SIZE);
	if (db == NULL || db->magic[0] != 0xdb || db->magic[1] != 0x30 ||
	    db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		printf("CAM: cmd-db invalid at %#lx\n", (unsigned long)CAM_CMD_DB_PA);
		return false;
	}
	cam_cmd_db_dump_interesting(db);

	rsc_base = ml_io_map(CAM_RSC_DRV2_PA, CAM_RSC_SIZE);
	if (rsc_base == 0) {
		printf("CAM: failed to map RPMh RSC\n");
		return false;
	}

	/* Vote mmcx.lvl >= 128 (SVS, fallback >= 64 LOW_SVS) required before touching CAMCC */
	e = cam_cmd_db_find(db, "mmcx.lvl", NULL, &data);
	if (e == NULL) {
		printf("CAM: ABORT — mmcx.lvl not found in cmd-db\n");
		return false;
	}
	uint32_t mmcx_vote = 2u;
	if (data != NULL && e->length >= 2) {
		uint32_t low_idx = 0, svs_idx = 0;
		bool have_low = false, have_svs = false;
		char lvls[160];
		int at = 0;

		lvls[0] = 0;
		for (unsigned l = 0; l < e->length / 2u && l < 16u; l++) {
			uint32_t lvl = (uint32_t)data[2u * l] | ((uint32_t)data[2u * l + 1u] << 8);

			if (l > 0 && lvl == 0) {
				break;
			}
			if (at < (int)sizeof(lvls) - 10) {
				at += snprintf(lvls + at, sizeof(lvls) - (size_t)at, " %u:%u", l, (unsigned)lvl);
			}
			if (!have_low && lvl >= 64u) {
				low_idx = l;
				have_low = true;
			}
			if (!have_svs && lvl >= 128u) {
				svs_idx = l;
				have_svs = true;
			}
		}
		printf("CAM: mmcx.lvl addr=%#x levels:%s\n", (unsigned)e->address, lvls);
		if (have_svs) {
			mmcx_vote = svs_idx;
		} else if (have_low) {
			mmcx_vote = low_idx;
		}
	}
	printf("CAM: voting mmcx.lvl addr=%#x idx=%u\n", (unsigned)e->address, (unsigned)mmcx_vote);
	uint32_t mmcx_addr = e->address;
	if (!cam_rpmh_write(rsc_base, &mmcx_addr, &mmcx_vote, 1u)) {
		printf("CAM: ABORT — mmcx.lvl vote failed\n");
		return false;
	}
	IOSleep(10);

	/* Rear IMX586 rails from raphael-sm8150-camera-sensor.dtsi */
	struct {
		const char *name;
		const char *alt;
		uint32_t mv;
		uint32_t mode;
	} rails[] = {
		{ "smpa5", NULL, 2000u, 7u },   /* pm8150_s5: cam_v_custom1 (1904-2040 mV) */
		{ "ldoa17", NULL, 3100u, 7u },  /* pm8150_l17: cam_v_custom2 (3100 mV) */
		{ "smpc8", NULL, 1352u, 7u },   /* pm8150l_s8: cam_vdig (1352 mV) */
		{ "bobc1", "B1c", 3300u, 2u },  /* pm8150l_bob: cam_vana (3008-4000 mV), BOB mode AUTO=2 */
	};

	for (unsigned r = 0; r < sizeof(rails) / sizeof(rails[0]); r++) {
		e = cam_cmd_db_find(db, rails[r].name, NULL, NULL);
		if (e == NULL && rails[r].alt != NULL) {
			e = cam_cmd_db_find(db, rails[r].alt, NULL, NULL);
		}
		if (e == NULL) {
			printf("CAM: VRM rail \"%s\" not found in cmd-db\n", rails[r].name);
			continue;
		}
		if (n + 3u > 16u) {
			break;
		}
		printf("CAM: queuing %s (addr=%#x mv=%u mode=%u)\n",
		    rails[r].name, (unsigned)e->address, (unsigned)rails[r].mv, (unsigned)rails[r].mode);
		addrs[n] = e->address + VRM_REG_VOLTAGE;
		vals[n] = rails[r].mv;
		n++;
		addrs[n] = e->address + VRM_REG_ENABLE;
		vals[n] = 1u;
		n++;
		addrs[n] = e->address + VRM_REG_MODE;
		vals[n] = rails[r].mode;
		n++;
	}

	if (n > 0) {
		cam_rpmh_write(rsc_base, addrs, vals, n);
	}
	IOSleep(10);
	return true;
}

static bool
cam_clk_enable(vm_offset_t base, uint32_t reg, const char *name)
{
	uint32_t v = cam_rd(base + reg);

	cam_wr(base + reg, v | 1u);
	for (unsigned i = 0; i < 5000; i++) {
		uint32_t cur = cam_rd(base + reg);

		if ((cur & (1u << 31)) == 0) {
			printf("CAM: clk %s (%#x) enabled -> %#x\n", name, (unsigned)reg, (unsigned)cur);
			return true;
		}
		IODelay(1);
	}
	printf("CAM: clk %s (%#x) HALT TIMEOUT (val=%#x)\n", name, (unsigned)reg, (unsigned)cam_rd(base + reg));
	return false;
}

static void
cam_clk_enable_delay(vm_offset_t base, uint32_t reg, const char *name)
{
	uint32_t v = cam_rd(base + reg);

	cam_wr(base + reg, v | 1u);
	IODelay(50);
	printf("CAM: clk %s (%#x) delay-enabled -> %#x\n", name, (unsigned)reg, (unsigned)cam_rd(base + reg));
}

static void
cam_rcg_xo(vm_offset_t base, uint32_t cmd_reg, const char *name)
{
	/* CFG_RCGR is at cmd_reg + 4: src=0 (BI_TCXO 19.2MHz), div=0 (/1), mode=0 */
	cam_wr(base + cmd_reg + 4u, 0u);
	uint32_t cmd = cam_rd(base + cmd_reg);
	cam_wr(base + cmd_reg, cmd | 1u);
	for (unsigned i = 0; i < 2000; i++) {
		if ((cam_rd(base + cmd_reg) & 1u) == 0) {
			printf("CAM: rcg %s (%#x) @ 19.2MHz OK\n", name, (unsigned)cmd_reg);
			return;
		}
		IODelay(1);
	}
	printf("CAM: rcg %s (%#x) update timeout (%#x)\n", name, (unsigned)cmd_reg,
	    (unsigned)cam_rd(base + cmd_reg));
}

static bool
cam_clocks_on(void)
{
	vm_offset_t gcc = ml_io_map(CAM_GCC_PA, CAM_GCC_SIZE);
	vm_offset_t camcc = ml_io_map(CAM_CC_PA, CAM_CC_SIZE);

	if (gcc == 0 || camcc == 0) {
		printf("CAM: failed to map GCC/CAMCC\n");
		return false;
	}
	cam_clk_enable_delay(gcc, GCC_CAMERA_AHB_CBCR, "gcc_camera_ahb");
	cam_clk_enable_delay(gcc, GCC_CAMERA_XO_CBCR, "gcc_camera_xo");
	IOSleep(100);

	/* Critical GDSC clock before toggling titan_top_gdsc */
	cam_wr(camcc + CAM_CC_GDSC_CLK_CBCR, cam_rd(camcc + CAM_CC_GDSC_CLK_CBCR) | 1u);
	IODelay(20);

	/* Enable titan_top_gdsc (clear BIT(0) SW_COLLAPSE, poll PWR_ON BIT(31)) */
	uint32_t gdscr = cam_rd(camcc + CAM_CC_TITAN_TOP_GDSCR);
	uint32_t cfg = cam_rd(camcc + CAM_CC_TITAN_TOP_CFG);
	printf("CAM: titan_top_gdsc before: gdscr=%#x cfg=%#x\n", (unsigned)gdscr, (unsigned)cfg);
	cam_wr(camcc + CAM_CC_TITAN_TOP_GDSCR, gdscr & ~1u);
	bool gdsc_ok = false;
	for (unsigned i = 0; i < 20000; i++) {
		gdscr = cam_rd(camcc + CAM_CC_TITAN_TOP_GDSCR);
		cfg = cam_rd(camcc + CAM_CC_TITAN_TOP_CFG);
		if ((gdscr & (1u << 31)) != 0 || (cfg & (1u << 31)) != 0) {
			gdsc_ok = true;
			break;
		}
		IODelay(1);
	}
	printf("CAM: titan_top_gdsc %s: gdscr=%#x cfg=%#x\n",
	    gdsc_ok ? "ON" : "TIMEOUT", (unsigned)gdscr, (unsigned)cfg);
	if (!gdsc_ok) {
		printf("CAM: ABORT — titan_top_gdsc did not power on\n");
		return false;
	}

	cam_rcg_xo(camcc, CAM_CC_SLOW_AHB_RCGR, "cam_cc_slow_ahb_src");
	cam_rcg_xo(camcc, CAM_CC_CAMNOC_AXI_RCGR, "cam_cc_camnoc_axi_src");
	cam_rcg_xo(camcc, CAM_CC_CCI_0_CMD_RCGR, "cam_cc_cci_0_src");
	cam_rcg_xo(camcc, CAM_CC_MCLK0_CMD_RCGR, "cam_cc_mclk0_src");

	bool cpas_ok = cam_clk_enable(camcc, CAM_CC_CPAS_AHB_CBCR, "cam_cc_cpas_ahb");
	cam_clk_enable_delay(camcc, CAM_CC_CORE_AHB_CBCR, "cam_cc_core_ahb");
	cam_clk_enable(camcc, CAM_CC_CAMNOC_AXI_CBCR, "cam_cc_camnoc_axi");
	cam_clk_enable(camcc, CAM_CC_CAMNOC_DCD_XO_CBCR, "cam_cc_camnoc_dcd_xo");
	bool cci_ok = cam_clk_enable(camcc, CAM_CC_CCI_0_CBCR, "cam_cc_cci_0");
	cam_clk_enable(camcc, CAM_CC_MCLK0_CBCR, "cam_cc_mclk0");

	/* Enable GCC camera AXI branches after titan_top_gdsc and cam_cc_camnoc_axi are on */
	cam_clk_enable(gcc, GCC_CAMERA_HF_AXI_CBCR, "gcc_camera_hf_axi");
	cam_clk_enable(gcc, GCC_CAMERA_SF_AXI_CBCR, "gcc_camera_sf_axi");
	return gdsc_ok && cpas_ok && cci_ok;
}

static void
cam_tlmm_pin_cfg(vm_offset_t pin_va, unsigned gpio, unsigned func, unsigned drive, unsigned pull,
    bool output, bool high)
{
	uint32_t cfg0 = cam_rd(pin_va + 0x0u);
	uint32_t io0 = cam_rd(pin_va + 0x4u);

	if (output) {
		uint32_t io1 = high ? (io0 | 2u) : (io0 & ~2u);
		cam_wr(pin_va + 0x4u, io1);
	}
	uint32_t cfg1 = (cfg0 & ~0x3ffu) | (pull & 3u) | ((func & 0xfu) << 2) |
	    ((drive & 7u) << 6) | (output ? (1u << 9) : 0u);
	cam_wr(pin_va + 0x0u, cfg1);

	uint32_t cfg2 = cam_rd(pin_va + 0x0u);
	uint32_t io2 = cam_rd(pin_va + 0x4u);
	printf("CAM: TLMM gpio%u cfg %#x->%#x io %#x->%#x\n",
	    gpio, (unsigned)cfg0, (unsigned)cfg2, (unsigned)io0, (unsigned)io2);
}

static vm_offset_t
cam_tlmm_map_pin(vm_offset_t tile_pa, unsigned gpio, const char *label)
{
	vm_offset_t pa = tile_pa + (vm_offset_t)gpio * 0x1000UL;

	printf("CAM: TLMM map gpio%u (%s) pa=%#lx\n", gpio, label, (unsigned long)pa);
	IOSleep(250);
	return ml_io_map(pa, CAM_TLMM_PAGE_SIZE);
}

static void
cam_pins_power_up(vm_offset_t *reset_va_out, uint32_t skip_mask)
{
	struct {
		vm_offset_t tile_pa;
		unsigned gpio;
		const char *label;
		unsigned func, drive, pull;
		bool output, high;
		unsigned settle_ms;
		bool is_reset;
	} pins[] = {
		{ CAM_TLMM_NORTH_PA, 97u, "viodd_1v8", 0u, 0u, 0u, true,  true,  2u, false },
		{ CAM_TLMM_NORTH_PA, 90u, "vdig_en",   0u, 0u, 0u, true,  true,  2u, false },
		{ CAM_TLMM_NORTH_PA, 13u, "mclk0",     1u, 0u, 0u, false, false, 0u, false },
		{ CAM_TLMM_NORTH_PA, 17u, "cci0_sda",  1u, 0u, 3u, false, false, 0u, false },
		{ CAM_TLMM_NORTH_PA, 18u, "cci0_scl",  1u, 0u, 3u, false, false, 0u, false },
		{ CAM_TLMM_EAST_PA,  28u, "camw_rst",  0u, 0u, 0u, true,  false, 5u, true  },
	};

	if (reset_va_out != NULL) {
		*reset_va_out = 0;
	}
	for (unsigned idx = 0; idx < sizeof(pins) / sizeof(pins[0]); idx++) {
		if (skip_mask & (1u << idx)) {
			printf("CAM: TLMM skipping gpio%u (%s)\n", pins[idx].gpio, pins[idx].label);
			IOSleep(250);
			continue;
		}
		vm_offset_t pin_va = cam_tlmm_map_pin(pins[idx].tile_pa, pins[idx].gpio, pins[idx].label);
		if (pin_va == 0) {
			printf("CAM: TLMM map failed for gpio%u (%s)\n", pins[idx].gpio, pins[idx].label);
			IOSleep(250);
			continue;
		}
		if (pins[idx].is_reset) {
			if (reset_va_out != NULL) {
				*reset_va_out = pin_va;
			}
			cam_tlmm_pin_cfg(pin_va, pins[idx].gpio, pins[idx].func, pins[idx].drive,
			    pins[idx].pull, true, false);
			IOSleep(5);
			cam_tlmm_pin_cfg(pin_va, pins[idx].gpio, pins[idx].func, pins[idx].drive,
			    pins[idx].pull, true, true);
			IOSleep(15);
		} else {
			cam_tlmm_pin_cfg(pin_va, pins[idx].gpio, pins[idx].func, pins[idx].drive,
			    pins[idx].pull, pins[idx].output, pins[idx].high);
			if (pins[idx].settle_ms > 0) {
				IOSleep(pins[idx].settle_ms);
			}
		}
		IOSleep(250);
	}
	printf("CAM: TLMM pins configured & IMX586 reset released\n");
}

static void
cam_cci_init_m0(vm_offset_t cci)
{
	/* CCI_CLK_RATE_19_2MHZ + I2C_MODE_STANDARD (100 kHz) from i2c-qcom-cci.c */
	cam_wr(cci + CCI_I2C_M0_SCL_CTL, (78u << 16) | 114u);
	cam_wr(cci + CCI_I2C_M0_SDA_CTL_0, (28u << 16) | 28u);
	cam_wr(cci + CCI_I2C_M0_SDA_CTL_1, (10u << 16) | 77u);
	cam_wr(cci + CCI_I2C_M0_SDA_CTL_2, 118u);
	cam_wr(cci + CCI_I2C_M0_MISC_CTL, (1u << 8) | (6u << 4) | 1u);
}

static void
cam_cci_clear_irqs(vm_offset_t cci, uint32_t mask)
{
	cam_wr(cci + CCI_IRQ_CLEAR_0, mask);
	cam_wr(cci + CCI_IRQ_GLOBAL_CLR, 1u);
}

static bool
cam_cci_reset(vm_offset_t cci, bool full)
{
	uint32_t mask = CCI_IRQ_M0_RD_DONE | CCI_IRQ_M0_Q0_REPORT | CCI_IRQ_M0_Q1_REPORT |
	    CCI_IRQ_RST_DONE_ACK | CCI_IRQ_M0_HALT_ACK | CCI_IRQ_M0_ERROR;

	if (!full) {
		cam_wr(cci + CCI_HALT_REQ, 1u);
		for (unsigned i = 0; i < 2000; i++) {
			uint32_t st = cam_rd(cci + CCI_IRQ_STATUS_0);

			if (st & CCI_IRQ_M0_HALT_ACK) {
				cam_cci_clear_irqs(cci, st);
				break;
			}
			IODelay(10);
		}
	}
	cam_wr(cci + CCI_IRQ_MASK_0, mask);
	cam_cci_clear_irqs(cci, 0xffffffffu);
	cam_wr(cci + CCI_RESET_CMD, full ? CCI_RESET_CMD_MASK : CCI_RESET_CMD_M0_MASK);
	for (unsigned i = 0; i < 5000; i++) {
		uint32_t st = cam_rd(cci + CCI_IRQ_STATUS_0);

		if (st & CCI_IRQ_RST_DONE_ACK) {
			cam_cci_clear_irqs(cci, st);
			cam_cci_init_m0(cci);
			return true;
		}
		IODelay(20);
	}
	printf("CAM: CCI reset timeout (irq=%#x)\n", (unsigned)cam_rd(cci + CCI_IRQ_STATUS_0));
	cam_cci_clear_irqs(cci, 0xffffffffu);
	cam_cci_init_m0(cci);
	return false;
}

static int
cam_cci_run_queue(vm_offset_t cci, unsigned q, uint32_t done_bit)
{
	uint32_t cnt = cam_rd(cci + CCI_I2C_M0_Qn_CUR(q));

	cam_wr(cci + CCI_I2C_M0_Qn_EXEC(q), cnt);
	cam_wr(cci + CCI_QUEUE_START, 1u << q);
	for (unsigned i = 0; i < 5000; i++) {
		uint32_t st = cam_rd(cci + CCI_IRQ_STATUS_0);

		if (st != 0) {
			cam_cci_clear_irqs(cci, st);
			if (st & CCI_IRQ_M0_ERROR) {
				int err = (st & CCI_IRQ_M0_NACK_ERR) ? -ENXIO : -EIO;

				cam_cci_reset(cci, false);
				return err;
			}
			if (st & done_bit) {
				return 0;
			}
		}
		IODelay(10);
	}
	cam_cci_reset(cci, false);
	return -ETIMEDOUT;
}

static int
cam_cci_write(vm_offset_t cci, uint8_t addr7, const uint8_t *buf, uint8_t len)
{
	uint8_t load[12] = { 0 };
	unsigned i = 0;

	if (len > 10) {
		return -EINVAL;
	}
	cam_cci_clear_irqs(cci, 0xffffffffu);
	cam_wr(cci + CCI_I2C_M0_Qn_LOAD(0), CCI_CMD_SET_PARAM | (((uint32_t)addr7 & 0x7fu) << 4));
	load[i++] = (uint8_t)(CCI_CMD_WRITE | ((uint32_t)len << 4));
	for (uint8_t j = 0; j < len; j++) {
		load[i++] = buf[j];
	}
	for (unsigned j = 0; j < i; j += 4u) {
		uint32_t w = (uint32_t)load[j] | ((uint32_t)load[j + 1u] << 8) |
		    ((uint32_t)load[j + 2u] << 16) | ((uint32_t)load[j + 3u] << 24);
		cam_wr(cci + CCI_I2C_M0_Qn_LOAD(0), w);
	}
	cam_wr(cci + CCI_I2C_M0_Qn_LOAD(0), CCI_CMD_REPORT | CCI_REPORT_IRQ_EN);
	return cam_cci_run_queue(cci, 0u, CCI_IRQ_M0_Q0_REPORT);
}

static int
cam_cci_read(vm_offset_t cci, uint8_t addr7, uint8_t *buf, uint16_t len)
{
	uint32_t words_read, words_exp;
	unsigned index = 0;
	bool first = true;
	int ret;

	if (len == 0 || len > 16) {
		return -EINVAL;
	}
	cam_cci_clear_irqs(cci, 0xffffffffu);
	cam_wr(cci + CCI_I2C_M0_Qn_LOAD(1), CCI_CMD_SET_PARAM | (((uint32_t)addr7 & 0x7fu) << 4));
	cam_wr(cci + CCI_I2C_M0_Qn_LOAD(1), CCI_CMD_READ | ((uint32_t)len << 4));
	ret = cam_cci_run_queue(cci, 1u, CCI_IRQ_M0_RD_DONE);
	if (ret < 0) {
		return ret;
	}
	words_read = cam_rd(cci + CCI_I2C_M0_READ_LVL);
	words_exp = (uint32_t)(len / 4u + 1u);
	if (words_read == 0 || words_read != words_exp) {
		return -EIO;
	}
	do {
		uint32_t val = cam_rd(cci + CCI_I2C_M0_READ_DATA);

		for (unsigned i = 0; i < 4u && index < len; i++) {
			if (first) {
				first = false;
				continue;
			}
			buf[index++] = (uint8_t)((val >> (i * 8u)) & 0xffu);
		}
	} while (--words_read);
	return 0;
}

static int
cam_cci_read_reg16(vm_offset_t cci, uint8_t addr7, uint16_t reg16, uint8_t *out, uint16_t len)
{
	uint8_t rb[2] = { (uint8_t)(reg16 >> 8), (uint8_t)(reg16 & 0xffu) };
	int ret = cam_cci_write(cci, addr7, rb, 2);

	if (ret < 0) {
		return ret;
	}
	return cam_cci_read(cci, addr7, out, len);
}

static void
raphael_cam_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t delay_s = 75u, wifi_on = 0, max_step = 5u, skip_pins = 0;
	vm_offset_t reset_va = 0, cci = 0;

	if (!PE_parse_boot_argn("wifi", &wifi_on, sizeof(wifi_on)) || wifi_on == 0) {
		delay_s = 15u;
	}
	PE_parse_boot_argn("raphael_cam_delay", &delay_s, sizeof(delay_s));
	PE_parse_boot_argn("raphael_cam_step", &max_step, sizeof(max_step));
	PE_parse_boot_argn("raphael_cam_skip_pins", &skip_pins, sizeof(skip_pins));
	for (uint32_t s = 0; s < delay_s; s++) {
		IOSleep(1000);
	}

	printf("CAM: Stage C1a probe starting (delay=%us step=%u skip_pins=%#x)\n",
	    (unsigned)delay_s, (unsigned)max_step, (unsigned)skip_pins);
	if (!cam_power_rails()) {
		printf("CAM: aborting before CAMCC/CCI0 due to power/mmcx failure\n");
		return;
	}
	IOSleep(300);
	if (max_step < 2u) {
		printf("CAM: stopped after step 1\n");
		return;
	}
	if (!cam_clocks_on()) {
		printf("CAM: aborting before CCI0 to avoid unclocked bus hang\n");
		return;
	}
	IOSleep(300);
	if (max_step < 3u) {
		printf("CAM: stopped after step 2\n");
		return;
	}
	cam_pins_power_up(&reset_va, skip_pins);
	IOSleep(300);
	if (max_step < 4u) {
		if (reset_va != 0) {
			cam_tlmm_pin_cfg(reset_va, 28, 0, 0, 0, true, false);
		}
		printf("CAM: stopped after step 3\n");
		return;
	}

	printf("CAM: mapping & reading CCI0 HW_VERSION (pa=%#lx)...\n", (unsigned long)CAM_CCI0_PA);
	IOSleep(250);
	cci = ml_io_map(CAM_CCI0_PA, CAM_CCI0_SIZE);
	if (cci == 0) {
		printf("CAM: failed to map CCI0\n");
		return;
	}
	printf("CAM: CCI0 HW_VERSION=%#x\n", (unsigned)cam_rd(cci + CCI_HW_VERSION));
	IOSleep(250);
	if (!cam_cci_reset(cci, true)) {
		printf("CAM: CCI0 initial reset failed; skipping scan\n");
		return;
	}
	if (max_step < 5u) {
		if (reset_va != 0) {
			cam_tlmm_pin_cfg(reset_va, 28, 0, 0, 0, true, false);
		}
		printf("CAM: stopped after step 4\n");
		return;
	}

	/* Explicit Sony IMX586 candidate register probes (model ID 0x0016 -> 0x0586) */
	static const uint8_t imx_addrs[] = { 0x10, 0x1a, 0x20, 0x34, 0x36 };
	for (unsigned i = 0; i < sizeof(imx_addrs) / sizeof(imx_addrs[0]); i++) {
		uint8_t a = imx_addrs[i];
		uint8_t id16[2] = { 0 }, rev = 0, id0[2] = { 0 };
		int r16 = cam_cci_read_reg16(cci, a, 0x0016u, id16, 2);
		int r18 = (r16 == 0) ? cam_cci_read_reg16(cci, a, 0x0018u, &rev, 1) : r16;
		int r0 = cam_cci_read_reg16(cci, a, 0x0000u, id0, 2);

		printf("CAM: IMX probe 7b=0x%02x (8b=0x%02x): reg16(0x0016)=%d [0x%02x%02x] rev=%d [0x%02x] reg16(0x0000)=%d [0x%02x%02x]\n",
		    a, (unsigned)(a << 1), r16, id16[0], id16[1], r18, rev, r0, id0[0], id0[1]);
	}

	/* Full CCI0 Master 0 7-bit bus scan */
	for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
		uint8_t b = 0;
		int r = cam_cci_read(cci, addr, &b, 1);

		if (r == 0) {
			printf("CAM: CCI0 M0 ACK at 7-bit 0x%02x (8-bit 0x%02x), read0=0x%02x\n",
			    addr, (unsigned)(addr << 1), b);
			if (addr >= 0x50 && addr <= 0x57) {
				uint8_t eep[16] = { 0 };
				if (cam_cci_read_reg16(cci, addr, 0x0000u, eep, 16) == 0) {
					printf("CAM: EEPROM 0x%02x [00..0f]: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
					    addr, eep[0], eep[1], eep[2], eep[3], eep[4], eep[5], eep[6], eep[7],
					    eep[8], eep[9], eep[10], eep[11], eep[12], eep[13], eep[14], eep[15]);
				}
			}
		}
	}

	/* Return sensor reset low cleanly until Stage C1b streaming */
	if (reset_va != 0) {
		cam_tlmm_pin_cfg(reset_va, 28, 0, 0, 0, true, false);
	}
	printf("CAM: Stage C1a probe complete\n");
}

void
raphael_cam_init(void)
{
	uint32_t on = 0;
	thread_t th = THREAD_NULL;

	if (!PE_parse_boot_argn("raphael_cam", &on, sizeof(on)) || on == 0) {
		return;
	}
	if (!sweet_board_raphael()) {
		printf("CAM: not raphael; raphael_cam=1 ignored\n");
		return;
	}
	if (kernel_thread_start(raphael_cam_thread, NULL, &th) == KERN_SUCCESS) {
		thread_set_thread_name(th, "raphael-cam");
		thread_deallocate(th);
		printf("CAM: raphael_cam_init armed\n");
	} else {
		printf("CAM: failed to start raphael-cam thread\n");
	}
}

#else /* !ARM64_BOARD_CONFIG_SWEET */
#include <sys/raphael_cam.h>
void raphael_cam_init(void) {}
#endif
