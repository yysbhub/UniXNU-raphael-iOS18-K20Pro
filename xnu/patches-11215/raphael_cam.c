/*
 * raphael (Redmi K20 Pro / Mi 9T Pro, SM8150) Camera Stage C1a + C1b hardware probe.
 *
 * Stage C1a: Brings up the power rails (RPMh ARC mmcx.lvl + VRM regulators),
 * clocks (GCC camera AHB/XO/AXI + CAMCC titan_top_gdsc, slow_ahb, cci_0,
 * mclk0 at 19.2 MHz), TLMM GPIOs (viodd/vdig load switches, MCLK0, CCI0 I2C,
 * reset), and polls QCOM CCI0 Master 0 (100 kHz Standard Mode) to probe the
 * rear primary Sony IMX586 sensor (reg 0x0016 -> 0x0586) and EEPROM/bus.
 *
 * Stage C1b-1: Brings up IFE_LITE_0 + CSID_LITE_0 + CSIPHY0 clocks, maps IFE
 * SMMU SIDs into sweet_smmu, allocates a <4GiB contiguous DMA buffer, runs
 * CSID_LITE_0 TPG (640x480 RAW10 color bars) -> IFE_LITE_0 WM0 RDI0 DMA, and
 * exposes the captured frame via sysctl kern.raphael_cam_frame.
 *
 * Strictly gated by boot-arg raphael_cam=1 and sweet_board_raphael(); on
 * any other boot or board it maps nothing and touches zero registers.
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_SWEET)

#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <mach/vm_types.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/param.h>
#include <sys/raphael_cam.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "sweet_board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern void IOSleep(unsigned int milliseconds);
extern void IODelay(unsigned int microseconds);
extern int sweet_smmu_map_sid(unsigned sid);
extern int sweet_smmu_map_low32(uint64_t pa, vm_size_t len, uint32_t *iova_out);
extern void sweet_smmu_read_fault(uint32_t *fsr, uint32_t *far_lo, uint32_t *far_hi, uint32_t *fsynr0);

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
#define CAM_CSIPHY0_PA          0x0ac65000UL
#define CAM_CSIPHY0_SIZE        0x1000UL
#define CAM_IFE_LITE0_PA        0x0acc4000UL
#define CAM_IFE_LITE0_SIZE      0x4000UL
#define CAM_CSID_LITE0_PA       0x0acc8000UL
#define CAM_CSID_LITE0_SIZE     0x1000UL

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
#define CAM_CC_CSI0PHYTIMER_RCGR 0x6004u
#define CAM_CC_CSI0PHYTIMER_CBCR 0x601cu
#define CAM_CC_CSIPHY0_CBCR     0x6020u
#define CAM_CC_SLOW_AHB_RCGR    0x7058u
#define CAM_CC_CPHY_RX_RCGR     0xa064u
#define CAM_CC_IFE_LITE_0_RCGR  0xc004u
#define CAM_CC_IFE_LITE_0_CBCR  0xc01cu
#define CAM_CC_IFE_LITE_0_CSID_RCGR 0xc020u
#define CAM_CC_IFE_LITE_0_CSID_CBCR 0xc038u
#define CAM_CC_IFE_LITE_0_CPHY_RX_CBCR 0xc040u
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

/* IFE_LITE_0 (cam_vfe_lite17x.h + camss-vfe-17x.c) */
#define VFE_HW_VERSION          0x0000u
#define VFE_GLOBAL_RESET_CMD    0x0018u
#define VFE_IRQ_CMD             0x0058u
#define VFE_IRQ_MASK_0          0x005cu
#define VFE_IRQ_MASK_1          0x0060u
#define VFE_IRQ_CLEAR_0         0x0064u
#define VFE_IRQ_CLEAR_1         0x0068u
#define VFE_IRQ_STATUS_0        0x006cu
#define VFE_IRQ_STATUS_1        0x0070u
#define VFE_VIOLATION_STATUS    0x007cu
#define VFE_REG_UPDATE_CMD      0x04acu
#define VFE_BUS_HW_VERSION      0x2000u
#define VFE_BUS_CGC_OVD         0x200cu
#define VFE_BUS_COMP_GRP_0      0x2010u
#define VFE_BUS_IRQ_MASK(n)     (0x2044u + 4u * (n))
#define VFE_BUS_IRQ_CLEAR(n)    (0x2050u + 4u * (n))
#define VFE_BUS_IRQ_STATUS(n)   (0x205cu + 4u * (n))
#define VFE_BUS_IRQ_CLEAR_GLOBAL 0x2068u
#define VFE_BUS_ADDR_SYNC_FRAME_HDR 0x2080u
#define VFE_BUS_ADDR_SYNC_NO_SYNC   0x2084u
#define VFE_BUS_TEST_BUS_CTRL   0x211cu
#define VFE_BUS_WM0_STATUS0     0x2200u
#define VFE_BUS_WM0_STATUS1     0x2204u
#define VFE_BUS_WM0_CFG         0x2208u
#define VFE_BUS_WM0_IMAGE_ADDR  0x2214u
#define VFE_BUS_WM0_IMAGE_ADDR_OFF 0x2218u
#define VFE_BUS_WM0_BUF_WIDTH_CFG 0x221cu
#define VFE_BUS_WM0_BUF_HEIGHT_CFG 0x2220u
#define VFE_BUS_WM0_PACKER_CFG  0x2224u
#define VFE_BUS_WM0_STRIDE      0x2228u
#define VFE_BUS_WM0_FRAME_INC   0x2258u
#define VFE_BUS_WM0_BURST_LIMIT 0x225cu
#define VFE_BUS_WM_DEBUG_STATUS_CFG 0x226cu

/* CSID_LITE_0 (cam_ife_csid_lite17x.h + camss-csid-gen2.c) */
#define CSID_HW_VERSION         0x0000u
#define CSID_RST_STROBES        0x0010u
#define CSID_RX_IRQ_STATUS      0x0020u
#define CSID_RX_IRQ_CLEAR       0x0028u
#define CSID_RDI0_IRQ_STATUS    0x0030u
#define CSID_RDI0_IRQ_MASK      0x0034u
#define CSID_RDI0_IRQ_CLEAR     0x0038u
#define CSID_TOP_IRQ_STATUS     0x0070u
#define CSID_TOP_IRQ_MASK       0x0074u
#define CSID_TOP_IRQ_CLEAR      0x0078u
#define CSID_IRQ_CMD            0x0080u
#define CSID_CSI2_RX_CFG0       0x0100u
#define CSID_CSI2_RX_CFG1       0x0104u
#define CSID_RDI0_CFG0          0x0200u
#define CSID_RDI0_CFG1          0x0204u
#define CSID_RDI0_CTRL          0x0208u
#define CSID_RDI0_FRM_DROP_PAT  0x020cu
#define CSID_RDI0_FRM_DROP_PER  0x0210u
#define CSID_RDI0_IRQ_SUB_PAT   0x0214u
#define CSID_RDI0_IRQ_SUB_PER   0x0218u
#define CSID_RDI0_PIX_DROP_PAT  0x0224u
#define CSID_RDI0_PIX_DROP_PER  0x0228u
#define CSID_RDI0_LINE_DROP_PAT 0x022cu
#define CSID_RDI0_LINE_DROP_PER 0x0230u
#define CSID_RDI0_STATUS        0x0250u
#define CSID_RDI0_FMT_MEAS0     0x0278u
#define CSID_RDI0_FMT_MEAS1     0x027cu
#define CSID_RDI0_FMT_MEAS2     0x0280u
#define CSID_RDI0_BYTE_CNTR_PING 0x02e0u
#define CSID_TPG_CTRL           0x0600u
#define CSID_TPG_VC_CFG0        0x0604u
#define CSID_TPG_VC_CFG1        0x0608u
#define CSID_TPG_LFSR_SEED      0x060cu
#define CSID_TPG_DT0_CFG0       0x0610u
#define CSID_TPG_DT0_CFG1       0x0614u
#define CSID_TPG_DT0_CFG2       0x0618u
#define CSID_TPG_COLOR_BARS_CFG 0x0640u
#define CSID_TPG_COLOR_BOX_CFG  0x0644u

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
		{ "ldoc3", NULL, 1200u, 7u },   /* pm8150l_l3: mipi-csi-vdd (1200 mV) */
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
cam_rcg_set(vm_offset_t base, uint32_t cmd_reg, uint32_t src_sel, uint32_t hid_div, const char *name)
{
	/* CFG_RCGR is at cmd_reg + 4: src in [10:8], hid_div (2*div - 1) in [4:0] */
	uint32_t cfg = ((src_sel & 7u) << 8) | (hid_div & 0x1fu);

	cam_wr(base + cmd_reg + 4u, cfg);
	uint32_t cmd = cam_rd(base + cmd_reg);
	cam_wr(base + cmd_reg, cmd | 1u);
	for (unsigned i = 0; i < 2000; i++) {
		if ((cam_rd(base + cmd_reg) & 1u) == 0) {
			printf("CAM: rcg %s (%#x) src=%u hid=%u OK (cfg=%#x)\n",
			    name, (unsigned)cmd_reg, (unsigned)src_sel, (unsigned)hid_div,
			    (unsigned)cam_rd(base + cmd_reg + 4u));
			return;
		}
		IODelay(1);
	}
	printf("CAM: rcg %s (%#x) update timeout (cmd=%#x cfg=%#x)\n", name, (unsigned)cmd_reg,
	    (unsigned)cam_rd(base + cmd_reg), (unsigned)cam_rd(base + cmd_reg + 4u));
}

static void
cam_rcg_xo(vm_offset_t base, uint32_t cmd_reg, const char *name)
{
	cam_rcg_set(base, cmd_reg, 0u, 0u, name);
}

static bool
cam_pll0_enable(vm_offset_t camcc)
{
	uint32_t mode = cam_rd(camcc + 0x00u);
	uint32_t opmode = cam_rd(camcc + 0x38u);

	if ((opmode & 1u) && (mode & 1u)) {
		printf("CAM: CAM_CC_PLL0 already enabled (mode=%#x status=%#x)\n",
		    (unsigned)mode, (unsigned)cam_rd(camcc + 0x30u));
		return true;
	}

	/* SM8150 cam_cc_pll0 (Trion Alpha PLL @ CAM_CC + 0x0: 1200MHz, even=600MHz, odd=400MHz) */
	cam_wr(camcc + 0x04u, 0x3eu);        /* L_VAL */
	cam_wr(camcc + 0x08u, 0x44u);        /* CAL_L_VAL = TRION_PLL_CAL_VAL */
	cam_wr(camcc + 0x40u, 0x8000u);      /* ALPHA_VAL */
	cam_wr(camcc + 0x18u, 0x20485699u);  /* CONFIG_CTL */
	cam_wr(camcc + 0x1cu, 0x00002267u);  /* CONFIG_CTL_U */
	cam_wr(camcc + 0x20u, 0x00000024u);  /* CONFIG_CTL_U1 */
	cam_wr(camcc + 0x0cu, 0x00003100u);  /* USER_CTL (out_even=/2, out_odd=/3) */
	cam_wr(camcc + 0x10u, 0x00000805u);  /* USER_CTL_U */
	cam_wr(camcc + 0x14u, 0x000000d0u);  /* USER_CTL_U1 */
	cam_wr(camcc + 0x24u, 0u);           /* TEST_CTL */
	cam_wr(camcc + 0x28u, 0u);           /* TEST_CTL_U */
	cam_wr(camcc + 0x2cu, 0x20u);        /* TEST_CTL_U1 */

	mode = (mode | (1u << 23)) & ~1u;    /* set PLL_UPDATE_BYPASS, clear PLL_OUTCTRL */
	cam_wr(camcc + 0x00u, mode);
	cam_wr(camcc + 0x38u, 0u);           /* OPMODE = PLL_STANDBY */
	mode |= (1u << 2);                   /* set PLL_RESET_N */
	cam_wr(camcc + 0x00u, mode);
	IODelay(10);

	cam_wr(camcc + 0x38u, 1u);           /* OPMODE = PLL_RUN */
	bool locked = false;
	for (unsigned i = 0; i < 5000; i++) {
		if (cam_rd(camcc + 0x00u) & (1u << 31)) { /* PLL_LOCK_DET */
			locked = true;
			break;
		}
		IODelay(10);
	}
	if (locked) {
		cam_wr(camcc + 0x0cu, cam_rd(camcc + 0x0cu) | 0x7u); /* PLL_OUT_MASK */
		cam_wr(camcc + 0x00u, cam_rd(camcc + 0x00u) | 0x1u); /* PLL_OUTCTRL */
	}
	printf("CAM: CAM_CC_PLL0 %s (mode=%#x status=%#x user_ctl=%#x)\n",
	    locked ? "LOCKED" : "TIMEOUT",
	    (unsigned)cam_rd(camcc + 0x00u),
	    (unsigned)cam_rd(camcc + 0x30u),
	    (unsigned)cam_rd(camcc + 0x0cu));
	IOSleep(250);
	return locked;
}

static bool
cam_clocks_on(vm_offset_t *camcc_out)
{
	vm_offset_t gcc = ml_io_map(CAM_GCC_PA, CAM_GCC_SIZE);
	vm_offset_t camcc = ml_io_map(CAM_CC_PA, CAM_CC_SIZE);

	if (camcc_out != NULL) {
		*camcc_out = camcc;
	}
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

static int
cam_cci_write_reg16(vm_offset_t cci, uint8_t addr7, uint16_t reg16, uint8_t val8)
{
	uint8_t wb[3] = { (uint8_t)(reg16 >> 8), (uint8_t)(reg16 & 0xffu), val8 };

	return cam_cci_write(cci, addr7, wb, 3);
}

struct cam_reg16_val8 {
	uint16_t reg;
	uint8_t val;
};

static int
cam_cci_write_table(vm_offset_t cci, uint8_t addr7, const struct cam_reg16_val8 *tbl, unsigned count)
{
	for (unsigned i = 0; i < count; i++) {
		int err = cam_cci_write_reg16(cci, addr7, tbl[i].reg, tbl[i].val);
		if (err != 0) {
			printf("CAM: CCI write_table failed at idx=%u reg=%#x val=%#x err=%d\n",
			    i, (unsigned)tbl[i].reg, (unsigned)tbl[i].val, err);
			return err;
		}
	}
	return 0;
}

static const struct cam_reg16_val8 imx586_init_regs[] = {
	{ 0x0136u, 0x13u }, { 0x0137u, 0x33u }, { 0x3c7eu, 0x07u }, { 0x3c7fu, 0x08u },
	{ 0x0111u, 0x02u }, { 0x380cu, 0x00u }, { 0x3c00u, 0x10u }, { 0x3c01u, 0x10u },
	{ 0x3c02u, 0x10u }, { 0x3c03u, 0x10u }, { 0x3c04u, 0x10u }, { 0x3c05u, 0x01u },
	{ 0x3c06u, 0x00u }, { 0x3c07u, 0x00u }, { 0x3c08u, 0x03u }, { 0x3c09u, 0xffu },
	{ 0x3c0au, 0x01u }, { 0x3c0bu, 0x00u }, { 0x3c0cu, 0x00u }, { 0x3c0du, 0x03u },
	{ 0x3c0eu, 0xffu }, { 0x3c0fu, 0x20u }, { 0x3f88u, 0x00u }, { 0x3f8eu, 0x00u },
	{ 0x5282u, 0x01u }, { 0x9004u, 0x14u }, { 0x9200u, 0xf4u }, { 0x9201u, 0xa7u },
	{ 0x9202u, 0xf4u }, { 0x9203u, 0xaau }, { 0x9204u, 0xf4u }, { 0x9205u, 0xadu },
	{ 0x9206u, 0xf4u }, { 0x9207u, 0xb0u }, { 0x9208u, 0xf4u }, { 0x9209u, 0xb3u },
	{ 0x920au, 0xb7u }, { 0x920bu, 0x34u }, { 0x920cu, 0xb7u }, { 0x920du, 0x36u },
	{ 0x920eu, 0xb7u }, { 0x920fu, 0x37u }, { 0x9210u, 0xb7u }, { 0x9211u, 0x38u },
	{ 0x9212u, 0xb7u }, { 0x9213u, 0x39u }, { 0x9214u, 0xb7u }, { 0x9215u, 0x3au },
	{ 0x9216u, 0xb7u }, { 0x9217u, 0x3cu }, { 0x9218u, 0xb7u }, { 0x9219u, 0x3du },
	{ 0x921au, 0xb7u }, { 0x921bu, 0x3eu }, { 0x921cu, 0xb7u }, { 0x921du, 0x3fu },
	{ 0x921eu, 0x77u }, { 0x921fu, 0x77u }, { 0x9222u, 0xc4u }, { 0x9223u, 0x4bu },
	{ 0x9224u, 0xc4u }, { 0x9225u, 0x4cu }, { 0x9226u, 0xc4u }, { 0x9227u, 0x4du },
	{ 0x9810u, 0x14u }, { 0x9814u, 0x14u }, { 0x99b2u, 0x20u }, { 0x99b3u, 0x0fu },
	{ 0x99b4u, 0x0fu }, { 0x99b5u, 0x0fu }, { 0x99b6u, 0x0fu }, { 0x99e4u, 0x0fu },
	{ 0x99e5u, 0x0fu }, { 0x99e6u, 0x0fu }, { 0x99e7u, 0x0fu }, { 0x99e8u, 0x0fu },
	{ 0x99e9u, 0x0fu }, { 0x99eau, 0x0fu }, { 0x99ebu, 0x0fu }, { 0x99ecu, 0x0fu },
	{ 0x99edu, 0x0fu }, { 0xa569u, 0x06u }, { 0xa679u, 0x20u }, { 0xc020u, 0x01u },
	{ 0xc61du, 0x00u }, { 0xc625u, 0x00u }, { 0xc638u, 0x03u }, { 0xc63bu, 0x01u },
	{ 0xe286u, 0x31u }, { 0xe2a6u, 0x32u }, { 0xe2c6u, 0x33u }, { 0x9852u, 0x00u },
	{ 0x9954u, 0x0fu }, { 0xa7adu, 0x01u }, { 0xa7cbu, 0x01u }, { 0xae09u, 0xffu },
	{ 0xae0au, 0xffu }, { 0xae12u, 0x58u }, { 0xae13u, 0x58u }, { 0xae15u, 0x10u },
	{ 0xae16u, 0x10u }, { 0xaf05u, 0x48u }, { 0xb07cu, 0x02u },
};

static const struct cam_reg16_val8 imx586_mode4_1920x1080_regs[] = {
	{ 0x0112u, 0x0au }, { 0x0113u, 0x0au }, { 0x0114u, 0x03u }, { 0x0342u, 0x15u },
	{ 0x0343u, 0x00u }, { 0x0340u, 0x04u }, { 0x0341u, 0x76u }, { 0x0344u, 0x00u },
	{ 0x0345u, 0x00u }, { 0x0346u, 0x03u }, { 0x0347u, 0x48u }, { 0x0348u, 0x1fu },
	{ 0x0349u, 0x3fu }, { 0x034au, 0x14u }, { 0x034bu, 0x27u }, { 0x0220u, 0x62u },
	{ 0x0222u, 0x01u }, { 0x0900u, 0x01u }, { 0x0901u, 0x44u }, { 0x0902u, 0x08u },
	{ 0x3140u, 0x00u }, { 0x3246u, 0x89u }, { 0x3247u, 0x89u }, { 0x3f15u, 0x00u },
	{ 0x0401u, 0x00u }, { 0x0404u, 0x00u }, { 0x0405u, 0x10u }, { 0x0408u, 0x00u },
	{ 0x0409u, 0x28u }, { 0x040au, 0x00u }, { 0x040bu, 0x00u }, { 0x040cu, 0x07u },
	{ 0x040du, 0x80u }, { 0x040eu, 0x04u }, { 0x040fu, 0x38u }, { 0x034cu, 0x07u },
	{ 0x034du, 0x80u }, { 0x034eu, 0x04u }, { 0x034fu, 0x38u }, { 0x0301u, 0x05u },
	{ 0x0303u, 0x04u }, { 0x0305u, 0x02u }, { 0x0306u, 0x00u }, { 0x0307u, 0xc0u },
	{ 0x030bu, 0x02u }, { 0x030du, 0x06u }, { 0x030eu, 0x01u }, { 0x030fu, 0xc6u },
	{ 0x0310u, 0x01u }, { 0x3620u, 0x00u }, { 0x3621u, 0x00u }, { 0x3c11u, 0x0cu },
	{ 0x3c12u, 0x05u }, { 0x3c13u, 0x2cu }, { 0x3f0cu, 0x00u }, { 0x3f14u, 0x00u },
	{ 0x3f80u, 0x02u }, { 0x3f81u, 0x67u }, { 0x3f8cu, 0x02u }, { 0x3f8du, 0x44u },
	{ 0x3ff8u, 0x00u }, { 0x3ff9u, 0x00u }, { 0x3ffeu, 0x01u }, { 0x3fffu, 0x90u },
	{ 0x0202u, 0x04u }, { 0x0203u, 0x46u }, { 0x0224u, 0x01u }, { 0x0225u, 0xf4u },
	{ 0x3fe0u, 0x01u }, { 0x3fe1u, 0xf4u }, { 0x0204u, 0x00u }, { 0x0205u, 0x70u },
	{ 0x0216u, 0x00u }, { 0x0217u, 0x70u }, { 0x0218u, 0x01u }, { 0x0219u, 0x00u },
	{ 0x020eu, 0x01u }, { 0x020fu, 0x00u }, { 0x0210u, 0x01u }, { 0x0211u, 0x00u },
	{ 0x0212u, 0x01u }, { 0x0213u, 0x00u }, { 0x0214u, 0x01u }, { 0x0215u, 0x00u },
	{ 0x3fe2u, 0x00u }, { 0x3fe3u, 0x70u }, { 0x3fe4u, 0x01u }, { 0x3fe5u, 0x00u },
	{ 0x3e20u, 0x01u }, { 0x3e3bu, 0x00u }, { 0x4434u, 0x00u }, { 0x4435u, 0xf8u },
};

static vm_offset_t cam_frame_va;
static uint64_t cam_frame_pa;
static vm_size_t cam_frame_alloc_size;
static uint32_t cam_frame_w = 640u;
static uint32_t cam_frame_h = 480u;
static uint32_t cam_frame_stride = 800u; /* RAW10 MIPI packed: 640 * 10 / 8 = 800 bytes/line */
static bool cam_frame_ready;

/* Persistent Stage C1b-2 / live streaming state */
static vm_offset_t cam_ctx_camcc;
static vm_offset_t cam_ctx_cci;
static vm_offset_t cam_ctx_reset_va;
static vm_offset_t cam_ctx_vfe;
static vm_offset_t cam_ctx_csid;
static vm_offset_t cam_ctx_csiphy;
static uint32_t cam_ctx_dma_iova;
static bool cam_ctx_ready;
static bool cam_sensor_inited;

#define CAM_NV12_W      960u
#define CAM_NV12_H      540u
#define CAM_NV12_BYTES  (CAM_NV12_W * CAM_NV12_H * 3u / 2u) /* 777,600 bytes */

static uint8_t *cam_nv12_buf;
static uint8_t *cam_nv12_snap;
static volatile uint32_t cam_frame_seq;
static volatile uint32_t cam_req;
static volatile uint32_t cam_streaming;
static volatile uint32_t cam_exp_reg = (0x0380u << 16) | 0x11a0u; /* gain=8x, exp=0x11a0 (~33ms) */
static volatile uint32_t cam_bayer_phase = 0u; /* 0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR */

static LCK_GRP_DECLARE(cam_lck_grp, "raphael_cam");
static LCK_MTX_DECLARE(cam_nv12_lock, &cam_lck_grp);

static const uint8_t cam_gamma_lut[256] = {
	  0u,  21u,  28u,  34u,  39u,  43u,  46u,  50u,  53u,  56u,  59u,  61u,  64u,  66u,  68u,  70u,
	 72u,  74u,  76u,  78u,  80u,  82u,  84u,  85u,  87u,  89u,  90u,  92u,  93u,  95u,  96u,  98u,
	 99u, 101u, 102u, 103u, 105u, 106u, 107u, 109u, 110u, 111u, 112u, 114u, 115u, 116u, 117u, 118u,
	119u, 120u, 122u, 123u, 124u, 125u, 126u, 127u, 128u, 129u, 130u, 131u, 132u, 133u, 134u, 135u,
	136u, 137u, 138u, 139u, 140u, 141u, 142u, 143u, 144u, 144u, 145u, 146u, 147u, 148u, 149u, 150u,
	151u, 151u, 152u, 153u, 154u, 155u, 156u, 156u, 157u, 158u, 159u, 160u, 160u, 161u, 162u, 163u,
	164u, 164u, 165u, 166u, 167u, 167u, 168u, 169u, 170u, 170u, 171u, 172u, 173u, 173u, 174u, 175u,
	175u, 176u, 177u, 178u, 178u, 179u, 180u, 180u, 181u, 182u, 182u, 183u, 184u, 184u, 185u, 186u,
	186u, 187u, 188u, 188u, 189u, 190u, 190u, 191u, 192u, 192u, 193u, 194u, 194u, 195u, 195u, 196u,
	197u, 197u, 198u, 199u, 199u, 200u, 200u, 201u, 202u, 202u, 203u, 203u, 204u, 205u, 205u, 206u,
	206u, 207u, 207u, 208u, 209u, 209u, 210u, 210u, 211u, 212u, 212u, 213u, 213u, 214u, 214u, 215u,
	215u, 216u, 217u, 217u, 218u, 218u, 219u, 219u, 220u, 220u, 221u, 221u, 222u, 223u, 223u, 224u,
	224u, 225u, 225u, 226u, 226u, 227u, 227u, 228u, 228u, 229u, 229u, 230u, 230u, 231u, 231u, 232u,
	232u, 233u, 233u, 234u, 234u, 235u, 235u, 236u, 236u, 237u, 237u, 238u, 238u, 239u, 239u, 240u,
	240u, 241u, 241u, 242u, 242u, 243u, 243u, 244u, 244u, 245u, 245u, 246u, 246u, 247u, 247u, 248u,
	248u, 249u, 249u, 249u, 250u, 250u, 251u, 251u, 252u, 252u, 253u, 253u, 254u, 254u, 255u, 255u,
};

static inline uint8_t
cam_clamp_u8(int32_t v)
{
	if (v < 0) return 0u;
	if (v > 255) return 255u;
	return (uint8_t)v;
}

static inline void
cam_extract_rgb(uint32_t phase, uint32_t p00, uint32_t p01, uint32_t p10, uint32_t p11,
    int32_t *r_out, int32_t *g_out, int32_t *b_out)
{
	switch (phase & 3u) {
	case 1u: /* GRBG */
		*r_out = (int32_t)p01;
		*g_out = (int32_t)((p00 + p11) >> 1);
		*b_out = (int32_t)p10;
		break;
	case 2u: /* GBRG */
		*r_out = (int32_t)p10;
		*g_out = (int32_t)((p00 + p11) >> 1);
		*b_out = (int32_t)p01;
		break;
	case 3u: /* BGGR */
		*r_out = (int32_t)p11;
		*g_out = (int32_t)((p01 + p10) >> 1);
		*b_out = (int32_t)p00;
		break;
	default: /* RGGB */
		*r_out = (int32_t)p00;
		*g_out = (int32_t)((p01 + p10) >> 1);
		*b_out = (int32_t)p11;
		break;
	}
}

static void
cam_raw10_to_nv12(const uint8_t *raw, uint8_t *nv12, uint32_t *avg8_out)
{
	uint64_t sr = 0, sg = 0, sb = 0, sum_raw = 0;
	uint32_t samples = 0;
	uint32_t phase = cam_bayer_phase & 3u;
	const uint32_t stride = 2400u;

	/* Subsampled stats on 960x540 super-pixel grid (step=8) */
	for (uint32_t by = 0; by < CAM_NV12_H; by += 8u) {
		const uint8_t *row0 = raw + (size_t)(by * 2u) * stride;
		const uint8_t *row1 = row0 + stride;
		for (uint32_t bx = 0; bx < CAM_NV12_W; bx += 8u) {
			uint32_t boff = (bx >> 1) * 5u + (bx & 1u) * 2u;
			uint32_t p00 = row0[boff], p01 = row0[boff + 1u];
			uint32_t p10 = row1[boff], p11 = row1[boff + 1u];
			int32_t r, g, b;
			cam_extract_rgb(phase, p00, p01, p10, p11, &r, &g, &b);
			sum_raw += p00 + p01 + p10 + p11;
			sr += (uint64_t)(r > 16 ? r - 16 : 0);
			sg += (uint64_t)(g > 16 ? g - 16 : 0);
			sb += (uint64_t)(b > 16 ? b - 16 : 0);
			samples++;
		}
	}

	uint32_t avg8 = samples ? (uint32_t)(sum_raw / (4u * samples)) : 0u;
	if (avg8_out != NULL) {
		*avg8_out = avg8;
	}
	if (nv12 == NULL) {
		return;
	}

	uint64_t mr = samples ? (sr / samples) : 1u;
	uint64_t mg = samples ? (sg / samples) : 1u;
	uint64_t mb = samples ? (sb / samples) : 1u;
	if (mr == 0) mr = 1u;
	if (mg == 0) mg = 1u;
	if (mb == 0) mb = 1u;

	uint32_t scale_r = (uint32_t)((mg * 256u) / mr);
	uint32_t scale_b = (uint32_t)((mg * 256u) / mb);
	if (scale_r < 192u) scale_r = 192u;
	if (scale_r > 512u) scale_r = 512u;
	if (scale_b < 192u) scale_b = 192u;
	if (scale_b > 512u) scale_b = 512u;

	/* Gentle digital brightness lift when dim (clamped [256..512] in Q8) */
	uint32_t norm_q8 = 256u;
	if (mg < 40u) {
		norm_q8 = (mg >= 12u) ? (uint32_t)((40u * 256u) / mg) : 512u;
		if (norm_q8 < 256u) norm_q8 = 256u;
		if (norm_q8 > 512u) norm_q8 = 512u;
	}
	uint32_t gain_r = (scale_r * norm_q8) >> 8;
	uint32_t gain_g = norm_q8;
	uint32_t gain_b = (scale_b * norm_q8) >> 8;

	uint8_t *y_plane = nv12;
	uint8_t *uv_plane = nv12 + (size_t)CAM_NV12_W * CAM_NV12_H;

	for (uint32_t by = 0; by < CAM_NV12_H; by += 2u) {
		const uint8_t *r0 = raw + (size_t)(by * 2u) * stride;
		const uint8_t *r1 = r0 + stride;
		const uint8_t *r2 = r1 + stride;
		const uint8_t *r3 = r2 + stride;
		uint8_t *y0 = y_plane + (size_t)by * CAM_NV12_W;
		uint8_t *y1 = y0 + CAM_NV12_W;
		uint8_t *uv = uv_plane + (size_t)(by >> 1) * CAM_NV12_W;

		for (uint32_t bx = 0; bx < CAM_NV12_W; bx += 2u) {
			uint32_t boff = (bx >> 1) * 5u;
			int32_t ra, ga, ba, rb, gb, bb, rc, gc, bc, rd, gd, bd;

			/* 4 adjacent 2x2 super-pixels: top-left(bx,by), top-right(bx+1,by), bot-left(bx,by+1), bot-right(bx+1,by+1) */
			cam_extract_rgb(phase, r0[boff], r0[boff + 1u], r1[boff], r1[boff + 1u], &ra, &ga, &ba);
			cam_extract_rgb(phase, r0[boff + 2u], r0[boff + 3u], r1[boff + 2u], r1[boff + 3u], &rb, &gb, &bb);
			cam_extract_rgb(phase, r2[boff], r2[boff + 1u], r3[boff], r3[boff + 1u], &rc, &gc, &bc);
			cam_extract_rgb(phase, r2[boff + 2u], r2[boff + 3u], r3[boff + 2u], r3[boff + 3u], &rd, &gd, &bd);

			int32_t cr0 = cam_gamma_lut[cam_clamp_u8((((ra > 16 ? ra - 16 : 0) * (int32_t)gain_r) >> 8))];
			int32_t cg0 = cam_gamma_lut[cam_clamp_u8((((ga > 16 ? ga - 16 : 0) * (int32_t)gain_g) >> 8))];
			int32_t cb0 = cam_gamma_lut[cam_clamp_u8((((ba > 16 ? ba - 16 : 0) * (int32_t)gain_b) >> 8))];

			int32_t cr1 = cam_gamma_lut[cam_clamp_u8((((rb > 16 ? rb - 16 : 0) * (int32_t)gain_r) >> 8))];
			int32_t cg1 = cam_gamma_lut[cam_clamp_u8((((gb > 16 ? gb - 16 : 0) * (int32_t)gain_g) >> 8))];
			int32_t cb1 = cam_gamma_lut[cam_clamp_u8((((bb > 16 ? bb - 16 : 0) * (int32_t)gain_b) >> 8))];

			int32_t cr2 = cam_gamma_lut[cam_clamp_u8((((rc > 16 ? rc - 16 : 0) * (int32_t)gain_r) >> 8))];
			int32_t cg2 = cam_gamma_lut[cam_clamp_u8((((gc > 16 ? gc - 16 : 0) * (int32_t)gain_g) >> 8))];
			int32_t cb2 = cam_gamma_lut[cam_clamp_u8((((bc > 16 ? bc - 16 : 0) * (int32_t)gain_b) >> 8))];

			int32_t cr3 = cam_gamma_lut[cam_clamp_u8((((rd > 16 ? rd - 16 : 0) * (int32_t)gain_r) >> 8))];
			int32_t cg3 = cam_gamma_lut[cam_clamp_u8((((gd > 16 ? gd - 16 : 0) * (int32_t)gain_g) >> 8))];
			int32_t cb3 = cam_gamma_lut[cam_clamp_u8((((bd > 16 ? bd - 16 : 0) * (int32_t)gain_b) >> 8))];

			y0[bx]      = cam_clamp_u8(16 + ((66 * cr0 + 129 * cg0 + 25 * cb0 + 128) >> 8));
			y0[bx + 1u] = cam_clamp_u8(16 + ((66 * cr1 + 129 * cg1 + 25 * cb1 + 128) >> 8));
			y1[bx]      = cam_clamp_u8(16 + ((66 * cr2 + 129 * cg2 + 25 * cb2 + 128) >> 8));
			y1[bx + 1u] = cam_clamp_u8(16 + ((66 * cr3 + 129 * cg3 + 25 * cb3 + 128) >> 8));

			int32_t Rm = (cr0 + cr1 + cr2 + cr3 + 2) >> 2;
			int32_t Gm = (cg0 + cg1 + cg2 + cg3 + 2) >> 2;
			int32_t Bm = (cb0 + cb1 + cb2 + cb3 + 2) >> 2;
			uv[bx]      = cam_clamp_u8(128 + ((-38 * Rm - 74 * Gm + 112 * Bm + 128) >> 8));
			uv[bx + 1u] = cam_clamp_u8(128 + ((112 * Rm - 94 * Gm - 18 * Bm + 128) >> 8));
		}
	}
}

static int
raphael_cam_frame_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (!cam_frame_ready || cam_frame_va == 0) {
		return ENOENT;
	}
	size_t bytes = (size_t)cam_frame_stride * (size_t)cam_frame_h;
	size_t total = 16u + bytes;
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, total);
	}
	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	sweet_dma_sync_va((const void *)cam_frame_va, bytes);
	uint32_t hdr[4] = { 0x4d414352u, cam_frame_w, cam_frame_h, cam_frame_stride }; /* 'RCAM' */
	int err = SYSCTL_OUT(req, hdr, sizeof(hdr));
	if (err == 0) {
		err = SYSCTL_OUT(req, (const void *)cam_frame_va, bytes);
	}
	return err;
}

static int
raphael_cam_nv12_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uid_t uid = kauth_getuid();
	if (uid != 0 && uid != 501) {
		return EPERM;
	}
	if (!cam_frame_ready || cam_nv12_buf == NULL || cam_nv12_snap == NULL || cam_frame_seq == 0u) {
		return ENOENT;
	}
	size_t total = 16u + CAM_NV12_BYTES;
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, total);
	}
	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	lck_mtx_lock(&cam_nv12_lock);
	uint32_t hdr[4] = { 0x31564e52u, CAM_NV12_W, CAM_NV12_H, cam_frame_seq }; /* 'RNV1' */
	memcpy(cam_nv12_snap, cam_nv12_buf, CAM_NV12_BYTES);
	lck_mtx_unlock(&cam_nv12_lock);

	int err = SYSCTL_OUT(req, hdr, sizeof(hdr));
	if (err == 0) {
		err = SYSCTL_OUT(req, cam_nv12_snap, CAM_NV12_BYTES);
	}
	return err;
}

static int
raphael_cam_ctrl_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = (int)cam_req;
	int err = sysctl_handle_int(oidp, &v, 0, req);
	if (err != 0 || !req->newptr) {
		return err;
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (!cam_ctx_ready) {
		return ENXIO;
	}
	if (v == 10) {
		cam_streaming = 1u;
		return 0;
	}
	if (v == 11) {
		cam_streaming = 0u;
		return 0;
	}
	if (v >= 1 && v <= 3) {
		cam_req = (uint32_t)v;
		for (unsigned t = 0; t < 200u && cam_req != 0u; t++) {
			IOSleep(20);
		}
		return (cam_req == 0u) ? 0 : ETIMEDOUT;
	}
	return EINVAL;
}

static int
raphael_cam_exp_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = (int)cam_exp_reg;
	int err = sysctl_handle_int(oidp, &v, 0, req);
	if (err != 0 || !req->newptr) {
		return err;
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	cam_exp_reg = (uint32_t)v;
	return 0;
}

static int
raphael_cam_bayer_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = (int)cam_bayer_phase;
	int err = sysctl_handle_int(oidp, &v, 0, req);
	if (err != 0 || !req->newptr) {
		return err;
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (v < 0 || v > 3) {
		return EINVAL;
	}
	cam_bayer_phase = (uint32_t)v;
	return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, raphael_cam_frame,
    CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, raphael_cam_frame_sysctl, "S",
    "Raphael camera captured frame: 16-byte RCAM header + raw payload");
SYSCTL_PROC(_kern, OID_AUTO, raphael_cam_nv12,
    CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, raphael_cam_nv12_sysctl, "S",
    "Raphael camera demosaiced 960x540 NV12 frame: 16-byte RNV1 header + NV12");
SYSCTL_PROC(_kern, OID_AUTO, raphael_cam_ctrl,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, raphael_cam_ctrl_sysctl, "I",
    "Raphael camera control: 1=optical 2=colorbars 3=AE 10=stream_on 11=stream_off");
SYSCTL_PROC(_kern, OID_AUTO, raphael_cam_exp,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, raphael_cam_exp_sysctl, "IU",
    "Raphael camera exposure/gain packed as (gain16<<16)|exp_lines");
SYSCTL_PROC(_kern, OID_AUTO, raphael_cam_bayer,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, raphael_cam_bayer_sysctl, "I",
    "Raphael camera Bayer phase: 0=RGGB 1=GRBG 2=GBRG 3=BGGR");

static void
cam_reserve_dma_buf(void)
{
	static const struct {
		vm_size_t sz;
		uint32_t w, h, stride;
	} candidates[] = {
		{ 3u * 1024u * 1024u, 640u, 480u, 800u },
		{ 512u * 1024u, 640u, 480u, 800u },
		{ 128u * 1024u, 320u, 240u, 400u },
	};

	if (cam_frame_va != 0) {
		return;
	}
	for (unsigned c = 0; c < sizeof(candidates) / sizeof(candidates[0]); c++) {
		vm_size_t try_sz = round_page(candidates[c].sz);
		vm_offset_t kva = 0;
		kern_return_t kr = kmem_alloc_contig(kernel_map, &kva, try_sz, 0, 0, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
		if (kr != KERN_SUCCESS || kva == 0) {
			printf("CAM: boot DMA reserve %lu KiB failed kr=%d\n",
			    (unsigned long)(try_sz >> 10), kr);
			continue;
		}
		ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)kva);
		if (pn == 0) {
			printf("CAM: boot DMA pmap_find_phys failed (%lu KiB)\n",
			    (unsigned long)(try_sz >> 10));
			continue;
		}
		bool contig = true;
		for (unsigned i = 1; i < (unsigned)(try_sz / PAGE_SIZE); i++) {
			if (pmap_find_phys(kernel_pmap, (addr64_t)(kva + (vm_offset_t)i * PAGE_SIZE)) != pn + i) {
				printf("CAM: boot DMA %lu KiB not contiguous at page %u\n",
				    (unsigned long)(try_sz >> 10), i);
				contig = false;
				break;
			}
		}
		if (!contig) {
			continue;
		}
		uint64_t pa = ptoa_64(pn);
		if ((pa & ~0x3fffffffULL) != ((pa + (uint64_t)try_sz - 1ULL) & ~0x3fffffffULL)) {
			printf("CAM: boot DMA %lu KiB pa=%#llx crosses 1GiB boundary\n",
			    (unsigned long)(try_sz >> 10), (unsigned long long)pa);
			continue;
		}
		cam_frame_va = kva;
		cam_frame_pa = pa;
		cam_frame_alloc_size = try_sz;
		cam_frame_w = candidates[c].w;
		cam_frame_h = candidates[c].h;
		cam_frame_stride = candidates[c].stride;
		printf("CAM: boot reserved %lu KiB contiguous DMA buf kva=%p pa=%#llx (%ux%u)\n",
		    (unsigned long)(try_sz >> 10), (void *)kva, (unsigned long long)pa,
		    (unsigned)cam_frame_w, (unsigned)cam_frame_h);
		return;
	}
}

static void
cam_vfe_reset_and_arm_wm0(vm_offset_t vfe, uint32_t dma_iova, vm_size_t bytes, bool quiet)
{
	if (!quiet) {
		printf("CAM: C1b resetting IFE_LITE_0...\n");
		IOSleep(250);
	}
	cam_wr(vfe + VFE_IRQ_CLEAR_0, 0xffffffffu);
	cam_wr(vfe + VFE_IRQ_CLEAR_1, 0xffffffffu);
	cam_wr(vfe + VFE_IRQ_CMD, 1u);
	cam_wr(vfe + VFE_IRQ_MASK_0, 1u << 31);
	__asm__ volatile ("dsb sy" : : : "memory");
	cam_wr(vfe + VFE_GLOBAL_RESET_CMD, 0x3f9fu);
	bool vfe_rst_ok = false;
	for (unsigned i = 0; i < 20000; i++) {
		if (cam_rd(vfe + VFE_IRQ_STATUS_0) & (1u << 31)) {
			vfe_rst_ok = true;
			break;
		}
		IODelay(1);
	}
	if (!quiet || !vfe_rst_ok) {
		printf("CAM: IFE_LITE_0 reset %s (irq0=%#x)\n",
		    vfe_rst_ok ? "OK" : "TIMEOUT", (unsigned)cam_rd(vfe + VFE_IRQ_STATUS_0));
	}
	cam_wr(vfe + VFE_IRQ_CLEAR_0, 0xffffffffu);
	cam_wr(vfe + VFE_IRQ_CLEAR_1, 0xffffffffu);
	cam_wr(vfe + VFE_IRQ_CMD, 1u);
	cam_wr(vfe + VFE_IRQ_MASK_0, 0xffffffffu);
	cam_wr(vfe + VFE_IRQ_MASK_1, 0xffffffffu);
	cam_wr(vfe + VFE_BUS_IRQ_CLEAR(0), 0xffffffffu);
	cam_wr(vfe + VFE_BUS_IRQ_CLEAR(1), 0xffffffffu);
	cam_wr(vfe + VFE_BUS_IRQ_CLEAR(2), 0xffffffffu);
	cam_wr(vfe + VFE_BUS_IRQ_CLEAR_GLOBAL, 1u);
	cam_wr(vfe + VFE_BUS_IRQ_MASK(0), 0xffffffffu);
	cam_wr(vfe + VFE_BUS_IRQ_MASK(1), 0xffffffffu);

	cam_wr(vfe + VFE_BUS_WM_DEBUG_STATUS_CFG, (1u << 1) | (1u << 7));
	cam_wr(vfe + VFE_BUS_ADDR_SYNC_FRAME_HDR, 0u);
	cam_wr(vfe + VFE_BUS_CGC_OVD, 0xfffffu);
	cam_wr(vfe + VFE_BUS_TEST_BUS_CTRL, 0u);
	cam_wr(vfe + VFE_BUS_ADDR_SYNC_NO_SYNC, 0x00ffffffu);
	cam_wr(vfe + VFE_BUS_COMP_GRP_0, 1u);
	cam_wr(vfe + VFE_BUS_WM0_BURST_LIMIT, 0xfu);
	cam_wr(vfe + VFE_BUS_WM0_BUF_WIDTH_CFG, 0xff01u);
	cam_wr(vfe + VFE_BUS_WM0_BUF_HEIGHT_CFG, 0u);
	cam_wr(vfe + VFE_BUS_WM0_PACKER_CFG, 0u);
	cam_wr(vfe + VFE_BUS_WM0_STRIDE, 0xff01u);
	cam_wr(vfe + VFE_BUS_WM0_IMAGE_ADDR, dma_iova);
	cam_wr(vfe + VFE_BUS_WM0_IMAGE_ADDR_OFF, 0u);
	cam_wr(vfe + VFE_BUS_WM0_FRAME_INC, (uint32_t)bytes);
	cam_wr(vfe + VFE_BUS_WM0_CFG, 1u | (1u << 1)); /* EN | MODE_MIPI_RAW */
	__asm__ volatile ("dsb sy" : : : "memory");
	cam_wr(vfe + VFE_REG_UPDATE_CMD, 0x2u);        /* REG_UPDATE_RDI(0) */
	__asm__ volatile ("dsb sy" : : : "memory");
	if (!quiet) {
		printf("CAM: C1b IFE_LITE_0 WM0 armed iova=%#x bytes=%lu\n",
		    (unsigned)dma_iova, (unsigned long)bytes);
		IOSleep(250);
	}
}

static void
cam_csid_reset_and_arm_rdi0(vm_offset_t csid, bool enable_tpg, uint32_t w, uint32_t h, bool quiet)
{
	if (!quiet) {
		printf("CAM: C1b resetting CSID_LITE_0 (tpg=%d %ux%u)...\n",
		    enable_tpg ? 1 : 0, (unsigned)w, (unsigned)h);
		IOSleep(250);
	}
	cam_wr(csid + CSID_TOP_IRQ_CLEAR, 1u);
	cam_wr(csid + CSID_IRQ_CMD, 1u);
	cam_wr(csid + CSID_TOP_IRQ_MASK, 1u);
	cam_wr(csid + CSID_IRQ_CMD, 1u);
	cam_wr(csid + CSID_RST_STROBES, 0x1eu);
	bool csid_rst_ok = false;
	for (unsigned i = 0; i < 20000; i++) {
		if (cam_rd(csid + CSID_TOP_IRQ_STATUS) & 1u) {
			csid_rst_ok = true;
			break;
		}
		IODelay(1);
	}
	if (!quiet || !csid_rst_ok) {
		printf("CAM: CSID_LITE_0 reset %s (top_irq=%#x)\n",
		    csid_rst_ok ? "OK" : "TIMEOUT", (unsigned)cam_rd(csid + CSID_TOP_IRQ_STATUS));
	}
	cam_wr(csid + CSID_TOP_IRQ_CLEAR, 0xffffffffu);
	cam_wr(csid + CSID_RX_IRQ_CLEAR, 0xffffffffu);
	cam_wr(csid + CSID_RDI0_IRQ_CLEAR, 0xffffffffu);
	cam_wr(csid + CSID_RDI0_IRQ_MASK, 0xffffffffu);
	cam_wr(csid + CSID_IRQ_CMD, 1u);

	if (enable_tpg) {
		/* TPG: VC=0, one-shot, 2 frames, Color Bars (payload_mode=8), RAW10 DT=0x2b */
		cam_wr(csid + CSID_TPG_VC_CFG0, (1u << 10) | (2u << 16));
		cam_wr(csid + CSID_TPG_VC_CFG1, (0x740u << 0) | (0x3ffu << 12));
		cam_wr(csid + CSID_TPG_LFSR_SEED, 0x12345678u);
		cam_wr(csid + CSID_TPG_DT0_CFG0, ((h & 0x1fffu) << 0) | ((w & 0x1fffu) << 16));
		cam_wr(csid + CSID_TPG_DT0_CFG1, 0x2bu);
		cam_wr(csid + CSID_TPG_DT0_CFG2, (8u << 0) | (0xbeu << 4) | (2u << 16));
		cam_wr(csid + CSID_TPG_COLOR_BARS_CFG, 0u);
		cam_wr(csid + CSID_TPG_COLOR_BOX_CFG, 0u);
	} else {
		cam_wr(csid + CSID_TPG_CTRL, 0u);
	}

	/* RDI0 payload-only + RX_CFG (4-lane 0x3210, PHY0) + RESUME */
	uint32_t rdi_cfg0 = (1u << 0) | (1u << 1) | (1u << 2) | (0xfu << 12) | (0x2bu << 16);
	cam_wr(csid + CSID_RDI0_CFG0, rdi_cfg0);
	cam_wr(csid + CSID_RDI0_CFG1, 2u);
	cam_wr(csid + CSID_RDI0_FRM_DROP_PER, 1u);
	cam_wr(csid + CSID_RDI0_FRM_DROP_PAT, 0u);
	cam_wr(csid + CSID_RDI0_IRQ_SUB_PER, 1u);
	cam_wr(csid + CSID_RDI0_IRQ_SUB_PAT, 0u);
	cam_wr(csid + CSID_RDI0_PIX_DROP_PER, 1u);
	cam_wr(csid + CSID_RDI0_PIX_DROP_PAT, 0u);
	cam_wr(csid + CSID_RDI0_LINE_DROP_PER, 1u);
	cam_wr(csid + CSID_RDI0_LINE_DROP_PAT, 0u);
	cam_wr(csid + CSID_RDI0_CTRL, 0u);
	cam_wr(csid + CSID_RDI0_CFG0, rdi_cfg0 | (1u << 31));
	cam_wr(csid + CSID_CSI2_RX_CFG0, 0x00032103u); /* 4 lanes, DL0..DL3 = 0,1,2,3, PHY0 */
	cam_wr(csid + CSID_CSI2_RX_CFG1, (1u << 0) | (1u << 6));
	cam_wr(csid + CSID_RDI0_CTRL, 1u);
	__asm__ volatile ("dsb sy" : : : "memory");
}

static void
cam_log_capture_stats(const char *tag, vm_offset_t vfe, vm_offset_t csid,
    uint32_t b0, uint32_t b1, vm_size_t bytes)
{
	uint32_t v0 = cam_rd(vfe + VFE_IRQ_STATUS_0);
	uint32_t v1 = cam_rd(vfe + VFE_IRQ_STATUS_1);
	uint32_t viol = cam_rd(vfe + VFE_VIOLATION_STATUS);
	uint32_t ws0 = cam_rd(vfe + VFE_BUS_WM0_STATUS0);
	uint32_t ws1 = cam_rd(vfe + VFE_BUS_WM0_STATUS1);
	uint32_t c_rdi_st = cam_rd(csid + CSID_RDI0_STATUS);
	uint32_t c_rdi_irq = cam_rd(csid + CSID_RDI0_IRQ_STATUS);
	uint32_t c_rx_irq = cam_rd(csid + CSID_RX_IRQ_STATUS);
	uint32_t c_bytes = cam_rd(csid + CSID_RDI0_BYTE_CNTR_PING);
	uint32_t c_fm0 = cam_rd(csid + CSID_RDI0_FMT_MEAS0);
	uint32_t c_fm1 = cam_rd(csid + CSID_RDI0_FMT_MEAS1);
	uint32_t c_fm2 = cam_rd(csid + CSID_RDI0_FMT_MEAS2);
	uint32_t sm_fsr = 0, sm_far0 = 0, sm_far1 = 0, sm_fsyn = 0;
	sweet_smmu_read_fault(&sm_fsr, &sm_far0, &sm_far1, &sm_fsyn);

	const uint8_t *p = (const uint8_t *)cam_frame_va;
	const uint8_t *m = p + (bytes / 2u);
	uint32_t changed = 0, nonzero = 0;
	for (vm_size_t i = 0; i < bytes; i++) {
		if (p[i] != 0x5au) {
			changed++;
		}
		if (p[i] != 0x00u) {
			nonzero++;
		}
	}
	printf("CAM: %s VFE irq0=%#x irq1=%#x viol=%#x bus0=%#x bus1=%#x wm0=%#x/%#x\n",
	    tag, (unsigned)v0, (unsigned)v1, (unsigned)viol, (unsigned)b0, (unsigned)b1,
	    (unsigned)ws0, (unsigned)ws1);
	printf("CAM: %s SMMU fsr=%#x far=%#x_%08x fsynr0=%#x\n",
	    tag, (unsigned)sm_fsr, (unsigned)sm_far1, (unsigned)sm_far0, (unsigned)sm_fsyn);
	printf("CAM: %s CSID rx_irq=%#x rdi_irq=%#x rdi_st=%#x byte_cntr=%u fm=%#x/%#x/%#x\n",
	    tag, (unsigned)c_rx_irq, (unsigned)c_rdi_irq, (unsigned)c_rdi_st, (unsigned)c_bytes,
	    (unsigned)c_fm0, (unsigned)c_fm1, (unsigned)c_fm2);
	printf("CAM: %s DMA changed=%u nonzero=%u/%lu bytes; first16=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
	    tag, (unsigned)changed, (unsigned)nonzero, (unsigned long)bytes,
	    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
	    p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
	printf("CAM: %s mid16=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
	    tag, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7],
	    m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
}

static void
cam_csiphy0_config_2ph(vm_offset_t csiphy, uint32_t settle_cnt)
{
	/* CSIPHY v1.1 reset sequence (cam_csiphy_1_1_hwreg.h) */
	cam_wr(csiphy + 0x0814u, 0x00u);
	IOSleep(5);
	cam_wr(csiphy + 0x0818u, 0x00u);
	cam_wr(csiphy + 0x081cu, 0x00u);
	cam_wr(csiphy + 0x0800u, 0x01u);
	IOSleep(1);
	cam_wr(csiphy + 0x0800u, 0x00u);

	/* Common 2-phase 4-lane setup: lane_enable=0xd5, skip 0x081c=0x72 (3-phase only) */
	cam_wr(csiphy + 0x0814u, 0xd5u);
	cam_wr(csiphy + 0x0818u, 0x01u);
	cam_wr(csiphy + 0x081cu, 0x02u);
	cam_wr(csiphy + 0x0800u, 0x01u);
	IOSleep(1);
	cam_wr(csiphy + 0x0800u, 0x00u);

	/* 4 data lanes + clock lane verbatim from csiphy_2ph_v1_1_reg (DL0, CLK, DL1, DL2, DL3) */
	static const uint16_t lane_bases[5] = { 0x0000u, 0x0700u, 0x0200u, 0x0400u, 0x0600u };
	for (unsigned i = 0; i < 5; i++) {
		uint16_t lb = lane_bases[i];
		bool is_clk = (i == 1u);

		cam_wr(csiphy + lb + 0x04u, 0x0cu);
		cam_wr(csiphy + lb + 0x2cu, 0x01u);
		cam_wr(csiphy + lb + 0x34u, 0x0fu);
		cam_wr(csiphy + lb + 0x1cu, 0x0au);
		cam_wr(csiphy + lb + 0x14u, 0x60u);
		if (is_clk) {
			cam_wr(csiphy + lb + 0x28u, 0x04u);
		}
		cam_wr(csiphy + lb + 0x3cu, 0xb8u);
		cam_wr(csiphy + lb + 0x00u, is_clk ? 0x80u : 0x90u);
		cam_wr(csiphy + lb + 0x08u, settle_cnt & 0xffu);
		if (is_clk) {
			cam_wr(csiphy + lb + 0x0cu, 0xa5u);
		}
		cam_wr(csiphy + lb + 0x10u, 0x52u);
		cam_wr(csiphy + lb + 0x38u, is_clk ? 0x1fu : 0xfeu);
		cam_wr(csiphy + lb + 0x60u, 0x00u);
		cam_wr(csiphy + lb + 0x64u, 0x7fu);
	}

	/* Clear and unmask CSIPHY0 v1.1 IRQ registers */
	static const uint8_t irq_masks[11] = {
		0xffu, 0xffu, 0xfbu, 0xffu, 0x7fu, 0xffu, 0xffu, 0xefu, 0xffu, 0xffu, 0xffu
	};
	for (unsigned i = 0; i < 11; i++) {
		cam_wr(csiphy + 0x0858u + 4u * i, 0xffu);
		cam_wr(csiphy + 0x082cu + 4u * i, irq_masks[i]);
	}
	cam_wr(csiphy + 0x0828u, 0x01u);
	__asm__ volatile ("dsb sy" : : : "memory");
	printf("CAM: CSIPHY0 2ph 4-lane configured (settle=%#x 0x814=%#x 0x818=%#x 0x81c=%#x 0x708=%#x)\n",
	    (unsigned)(settle_cnt & 0xffu),
	    (unsigned)cam_rd(csiphy + 0x0814u), (unsigned)cam_rd(csiphy + 0x0818u),
	    (unsigned)cam_rd(csiphy + 0x081cu), (unsigned)cam_rd(csiphy + 0x0708u));
	IOSleep(250);
}

static bool
cam_imx586_ensure_inited(void)
{
	if (cam_sensor_inited) {
		return true;
	}
	if (cam_ctx_cci == 0 || cam_ctx_reset_va == 0) {
		return false;
	}
	printf("CAM: C1b-2 releasing IMX586 reset and programming init + Mode4 (1920x1080)...\n");
	IOSleep(250);
	cam_tlmm_pin_cfg(cam_ctx_reset_va, 28, 0, 0, 0, true, true);
	IOSleep(5);

	uint8_t id16[2] = { 0 };
	int idr = cam_cci_read_reg16(cam_ctx_cci, 0x1au, 0x0016u, id16, 2);
	printf("CAM: C1b-2 IMX586 id check=%d [0x%02x%02x]\n", idr, id16[0], id16[1]);
	if (idr != 0) {
		cam_tlmm_pin_cfg(cam_ctx_reset_va, 28, 0, 0, 0, true, false);
		printf("CAM: C1b-2 aborted — IMX586 CCI read failed\n");
		return false;
	}
	if (cam_cci_write_table(cam_ctx_cci, 0x1au, imx586_init_regs,
	    (unsigned)(sizeof(imx586_init_regs) / sizeof(imx586_init_regs[0]))) != 0 ||
	    cam_cci_write_table(cam_ctx_cci, 0x1au, imx586_mode4_1920x1080_regs,
	    (unsigned)(sizeof(imx586_mode4_1920x1080_regs) / sizeof(imx586_mode4_1920x1080_regs[0]))) != 0) {
		cam_tlmm_pin_cfg(cam_ctx_reset_va, 28, 0, 0, 0, true, false);
		printf("CAM: C1b-2 aborted — IMX586 register table write failed\n");
		return false;
	}
	/* Raise frame length from 0x0476 (120fps) to 0x11d8 (~30fps) so 33ms exposure latches */
	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0340u, 0x11u);
	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0341u, 0xd8u);
	cam_sensor_inited = true;
	return true;
}

static bool
cam_imx586_capture_once(bool sensor_tpg, uint32_t exp_lines, uint32_t gain_reg,
    unsigned skip_frames, uint32_t *avg8_out, bool quiet)
{
	const uint32_t w = 1920u, h = 1080u, stride = 2400u;
	const vm_size_t bytes = (vm_size_t)stride * (vm_size_t)h; /* 2,592,000 bytes */

	if (!cam_ctx_ready || cam_frame_alloc_size < bytes || !cam_imx586_ensure_inited()) {
		return false;
	}
	if (exp_lines < 0x0020u) exp_lines = 0x0020u;
	if (exp_lines > 0x11c0u) exp_lines = 0x11c0u;
	if (gain_reg > 0x03e0u) gain_reg = 0x03e0u;

	if (!quiet) {
		memset((void *)cam_frame_va, 0x5a, bytes);
		sweet_dma_sync_va((const void *)cam_frame_va, bytes);
	}
	cam_vfe_reset_and_arm_wm0(cam_ctx_vfe, cam_ctx_dma_iova, bytes, quiet);
	cam_csid_reset_and_arm_rdi0(cam_ctx_csid, false, w, h, quiet);

	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0104u, 0x01u); /* group parameter hold */
	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0340u, 0x11u);
	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0341u, 0xd8u);
	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0202u, (uint8_t)((exp_lines >> 8) & 0xffu));
	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0203u, (uint8_t)(exp_lines & 0xffu));
	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0204u, (uint8_t)((gain_reg >> 8) & 0xffu));
	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0205u, (uint8_t)(gain_reg & 0xffu));
	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0601u, sensor_tpg ? 0x02u : 0x00u);
	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0104u, 0x00u);

	if (!quiet) {
		printf("CAM: C1b-2 IMX586 STREAM ON (tpg=%d exp=%#x gain=%#x skip=%u)...\n",
		    sensor_tpg ? 1 : 0, (unsigned)exp_lines, (unsigned)gain_reg, skip_frames);
	}
	int son = cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0100u, 0x01u);
	if (son != 0) {
		printf("CAM: C1b-2 stream on failed err=%d\n", son);
		return false;
	}

	uint32_t b0 = 0, b1 = 0;
	for (unsigned f = 0; f <= skip_frames; f++) {
		b0 = 0;
		b1 = 0;
		for (unsigned i = 0; i < 80; i++) {
			IOSleep(5);
			b0 = cam_rd(cam_ctx_vfe + VFE_BUS_IRQ_STATUS(0));
			b1 = cam_rd(cam_ctx_vfe + VFE_BUS_IRQ_STATUS(1));
			if ((b0 & (1u << 5)) || (b1 & 1u)) {
				break;
			}
		}
		if (f < skip_frames) {
			cam_wr(cam_ctx_vfe + VFE_BUS_IRQ_CLEAR(0), 0xffffffffu);
			cam_wr(cam_ctx_vfe + VFE_BUS_IRQ_CLEAR(1), 0xffffffffu);
			cam_wr(cam_ctx_vfe + VFE_BUS_IRQ_CLEAR(2), 0xffffffffu);
			cam_wr(cam_ctx_vfe + VFE_BUS_IRQ_CLEAR_GLOBAL, 1u);
			cam_wr(cam_ctx_vfe + VFE_BUS_WM0_IMAGE_ADDR, cam_ctx_dma_iova);
			__asm__ volatile ("dsb sy" : : : "memory");
			cam_wr(cam_ctx_vfe + VFE_REG_UPDATE_CMD, 0x2u);
			__asm__ volatile ("dsb sy" : : : "memory");
		}
	}

	cam_cci_write_reg16(cam_ctx_cci, 0x1au, 0x0100u, 0x00u); /* software standby (gpio28 stays HIGH) */
	cam_wr(cam_ctx_vfe + VFE_BUS_WM0_CFG, 0u);
	sweet_dma_sync_va((const void *)cam_frame_va, bytes);

	uint32_t avg8 = 0;
	lck_mtx_lock(&cam_nv12_lock);
	cam_raw10_to_nv12((const uint8_t *)cam_frame_va, cam_nv12_buf, &avg8);
	cam_frame_w = w;
	cam_frame_h = h;
	cam_frame_stride = stride;
	cam_frame_ready = true;
	cam_frame_seq++;
	uint32_t seq = cam_frame_seq;
	lck_mtx_unlock(&cam_nv12_lock);

	if (avg8_out != NULL) {
		*avg8_out = avg8;
	}
	if (!quiet) {
		printf("CAM: C1b-2 CSIPHY0 irq 8b0=%#x 8b4=%#x 8b8=%#x 8bc=%#x (seq=%u avg8=%u)\n",
		    (unsigned)cam_rd(cam_ctx_csiphy + 0x08b0u), (unsigned)cam_rd(cam_ctx_csiphy + 0x08b4u),
		    (unsigned)cam_rd(cam_ctx_csiphy + 0x08b8u), (unsigned)cam_rd(cam_ctx_csiphy + 0x08bcu),
		    (unsigned)seq, (unsigned)avg8);
		cam_log_capture_stats("C1b-2", cam_ctx_vfe, cam_ctx_csid, b0, b1, bytes);
	}
	return true;
}

static void
cam_imx586_capture_ae(void)
{
	uint32_t cur = cam_exp_reg;
	uint32_t gain = (cur >> 16) & 0xffffu;
	uint32_t exp = cur & 0xffffu;
	uint32_t avg8 = 0;

	if (exp == 0u) exp = 0x11a0u;
	for (unsigned step = 0; step < 3u; step++) {
		if (!cam_imx586_capture_once(false, exp, gain, 2u, &avg8, false)) {
			break;
		}
		printf("CAM: AE step %u: exp=%#x gain=%#x -> avg8=%u\n",
		    step, (unsigned)exp, (unsigned)gain, (unsigned)avg8);
		if (avg8 < 40u && gain < 0x03c0u) {
			exp = 0x11a0u;
			gain = (gain < 0x0340u) ? 0x0340u : 0x03c0u;
		} else if (avg8 > 140u) {
			if (gain > 0x0070u) {
				gain = (gain > 0x0200u) ? 0x0200u : 0x0070u;
			} else if (exp > 0x0080u) {
				exp >>= 1;
			} else {
				break;
			}
		} else {
			break;
		}
	}
	cam_exp_reg = ((gain & 0xffffu) << 16) | (exp & 0xffffu);
}

static bool
cam_stage_c1b2_init(vm_offset_t camcc, vm_offset_t cci, vm_offset_t reset_va,
    vm_offset_t vfe, vm_offset_t csid, vm_offset_t csiphy, uint32_t dma_iova)
{
	uint32_t sensor_tpg = 0u, settle = 0x18u;
	const vm_size_t bytes = (vm_size_t)2400u * (vm_size_t)1080u;

	PE_parse_boot_argn("raphael_cam_sensor_tpg", &sensor_tpg, sizeof(sensor_tpg));
	PE_parse_boot_argn("raphael_cam_settle", &settle, sizeof(settle));

	if (cam_frame_alloc_size < bytes || cci == 0 || reset_va == 0 || csiphy == 0) {
		printf("CAM: C1b-2 aborted — missing prereqs (alloc=%lu need=%lu cci=%p reset=%p csiphy=%p)\n",
		    (unsigned long)cam_frame_alloc_size, (unsigned long)bytes,
		    (void *)cci, (void *)reset_va, (void *)csiphy);
		return false;
	}
	if (cam_nv12_buf == NULL) {
		cam_nv12_buf = kalloc_data(CAM_NV12_BYTES, Z_WAITOK | Z_ZERO);
	}
	if (cam_nv12_snap == NULL) {
		cam_nv12_snap = kalloc_data(CAM_NV12_BYTES, Z_WAITOK | Z_ZERO);
	}
	if (cam_nv12_buf == NULL || cam_nv12_snap == NULL) {
		printf("CAM: C1b-2 aborted — NV12 buffer alloc failed\n");
		return false;
	}

	printf("CAM: Stage C1b-2 init (IMX586 1920x1080 30fps + NV12 960x540 sensor_tpg=%u settle=%#x)...\n",
	    (unsigned)sensor_tpg, (unsigned)settle);
	IOSleep(250);

	if (!cam_pll0_enable(camcc)) {
		printf("CAM: C1b-2 aborted — CAM_CC_PLL0 failed to lock\n");
		return false;
	}
	cam_rcg_set(camcc, CAM_CC_CAMNOC_AXI_RCGR, 2u, 7u, "cam_cc_camnoc_axi_src");
	cam_rcg_set(camcc, CAM_CC_CSI0PHYTIMER_RCGR, 2u, 3u, "cam_cc_csi0phytimer_src");
	cam_rcg_set(camcc, CAM_CC_CPHY_RX_RCGR, 3u, 1u, "cam_cc_cphy_rx_src");
	cam_rcg_set(camcc, CAM_CC_IFE_LITE_0_RCGR, 3u, 1u, "cam_cc_ife_lite_0_src");
	cam_rcg_set(camcc, CAM_CC_IFE_LITE_0_CSID_RCGR, 3u, 1u, "cam_cc_ife_lite_0_csid_src");
	IOSleep(250);

	cam_csiphy0_config_2ph(csiphy, settle);

	cam_ctx_camcc = camcc;
	cam_ctx_cci = cci;
	cam_ctx_reset_va = reset_va;
	cam_ctx_vfe = vfe;
	cam_ctx_csid = csid;
	cam_ctx_csiphy = csiphy;
	cam_ctx_dma_iova = dma_iova;
	cam_ctx_ready = true;

	if (sensor_tpg != 0u) {
		cam_imx586_capture_once(true, 0x11a0u, 0x0070u, 2u, NULL, false);
	} else {
		cam_imx586_capture_ae();
	}
	return true;
}

static void
cam_stage_c1b_tpg(vm_offset_t camcc, vm_offset_t cci, vm_offset_t reset_va)
{
	uint32_t c1b_step = 4u, mode = 1u;

	PE_parse_boot_argn("raphael_cam_c1b_step", &c1b_step, sizeof(c1b_step));
	PE_parse_boot_argn("raphael_cam_mode", &mode, sizeof(mode));
	if (camcc == 0) {
		printf("CAM: C1b aborted — camcc unmapped\n");
		return;
	}
	printf("CAM: Stage C1b-1 starting (CSIPHY0 + CSID_LITE_0 TPG + IFE_LITE_0 DMA, c1b_step=%u mode=%u)...\n",
	    (unsigned)c1b_step, (unsigned)mode);
	IOSleep(250);

	cam_rcg_xo(camcc, CAM_CC_CSI0PHYTIMER_RCGR, "cam_cc_csi0phytimer_src");
	cam_rcg_xo(camcc, CAM_CC_CPHY_RX_RCGR, "cam_cc_cphy_rx_src");
	cam_rcg_xo(camcc, CAM_CC_IFE_LITE_0_RCGR, "cam_cc_ife_lite_0_src");
	cam_rcg_xo(camcc, CAM_CC_IFE_LITE_0_CSID_RCGR, "cam_cc_ife_lite_0_csid_src");

	bool c0 = cam_clk_enable(camcc, CAM_CC_CSI0PHYTIMER_CBCR, "cam_cc_csi0phytimer");
	bool c1 = cam_clk_enable(camcc, CAM_CC_CSIPHY0_CBCR, "cam_cc_csiphy0");
	bool c2 = cam_clk_enable(camcc, CAM_CC_IFE_LITE_0_CBCR, "cam_cc_ife_lite_0");
	bool c3 = cam_clk_enable(camcc, CAM_CC_IFE_LITE_0_CSID_CBCR, "cam_cc_ife_lite_0_csid");
	bool c4 = cam_clk_enable(camcc, CAM_CC_IFE_LITE_0_CPHY_RX_CBCR, "cam_cc_ife_lite_0_cphy_rx");
	if (!c2 || !c3) {
		printf("CAM: C1b aborting before MMIO — ife_lite_0/csid clock halt failed (c0=%d c1=%d c2=%d c3=%d c4=%d)\n",
		    c0, c1, c2, c3, c4);
		return;
	}
	IOSleep(250);

	printf("CAM: mapping IFE_LITE_0 pa=%#lx...\n", (unsigned long)CAM_IFE_LITE0_PA);
	IOSleep(250);
	vm_offset_t vfe = ml_io_map(CAM_IFE_LITE0_PA, CAM_IFE_LITE0_SIZE);
	if (vfe == 0) {
		printf("CAM: failed to map IFE_LITE_0\n");
		return;
	}
	printf("CAM: IFE_LITE_0 HW_VERSION=%#x BUS_HW_VERSION=%#x\n",
	    (unsigned)cam_rd(vfe + VFE_HW_VERSION), (unsigned)cam_rd(vfe + VFE_BUS_HW_VERSION));
	IOSleep(250);

	printf("CAM: mapping CSID_LITE_0 pa=%#lx...\n", (unsigned long)CAM_CSID_LITE0_PA);
	IOSleep(250);
	vm_offset_t csid = ml_io_map(CAM_CSID_LITE0_PA, CAM_CSID_LITE0_SIZE);
	if (csid == 0) {
		printf("CAM: failed to map CSID_LITE_0\n");
		return;
	}
	printf("CAM: CSID_LITE_0 HW_VERSION=%#x\n", (unsigned)cam_rd(csid + CSID_HW_VERSION));
	IOSleep(250);

	printf("CAM: mapping CSIPHY0 pa=%#lx...\n", (unsigned long)CAM_CSIPHY0_PA);
	IOSleep(250);
	vm_offset_t csiphy = ml_io_map(CAM_CSIPHY0_PA, CAM_CSIPHY0_SIZE);
	if (csiphy != 0) {
		printf("CAM: CSIPHY0 0x800=%#x 0x818=%#x\n",
		    (unsigned)cam_rd(csiphy + 0x800u), (unsigned)cam_rd(csiphy + 0x818u));
	}
	IOSleep(250);

	vm_size_t bytes = (vm_size_t)cam_frame_stride * (vm_size_t)cam_frame_h;
	if (cam_frame_va == 0 || cam_frame_pa == 0 || cam_frame_alloc_size < bytes) {
		printf("CAM: C1b aborted — no boot-reserved DMA buffer (va=%p pa=%#llx alloc=%lu need=%lu)\n",
		    (void *)cam_frame_va, (unsigned long long)cam_frame_pa,
		    (unsigned long)cam_frame_alloc_size, (unsigned long)bytes);
		return;
	}

	printf("CAM: C1b mapping 8 IFE SMMU SIDs via sweet_smmu...\n");
	IOSleep(250);
	static const unsigned ife_sids[] = { 0x840u, 0x860u, 0xa40u, 0xa60u, 0xc40u, 0xc60u, 0xe40u, 0xe60u };
	for (unsigned s = 0; s < sizeof(ife_sids) / sizeof(ife_sids[0]); s++) {
		int err = sweet_smmu_map_sid(ife_sids[s]);
		printf("CAM: SMMU map sid=%#x -> %d\n", ife_sids[s], err);
		if (err != 0) {
			printf("CAM: C1b aborted — SMMU map sid=%#x failed (%d)\n", ife_sids[s], err);
			return;
		}
	}
	IOSleep(250);

	printf("CAM: C1b aliasing pa=%#llx (%lu KiB) into sweet_smmu low32 IOVA...\n",
	    (unsigned long long)cam_frame_pa, (unsigned long)(cam_frame_alloc_size >> 10));
	IOSleep(250);
	uint32_t dma_iova = 0;
	int low_err = sweet_smmu_map_low32(cam_frame_pa, cam_frame_alloc_size, &dma_iova);
	if (low_err != 0 || dma_iova == 0) {
		printf("CAM: C1b aborted — sweet_smmu_map_low32 failed err=%d iova=%#x\n",
		    low_err, (unsigned)dma_iova);
		return;
	}
	IOSleep(250);

	if (c1b_step < 2u) {
		printf("CAM: C1b stopped after c1b_step 1 (SMMU + low32)\n");
		return;
	}

	memset((void *)cam_frame_va, 0x5a, bytes);
	sweet_dma_sync_va((const void *)cam_frame_va, bytes);
	printf("CAM: DMA buf kva=%p pa=%#llx iova=%#x size=%lu stride=%u (%ux%u)\n",
	    (void *)cam_frame_va, (unsigned long long)cam_frame_pa, (unsigned)dma_iova,
	    (unsigned long)bytes, (unsigned)cam_frame_stride,
	    (unsigned)cam_frame_w, (unsigned)cam_frame_h);
	IOSleep(250);

	cam_vfe_reset_and_arm_wm0(vfe, dma_iova, bytes, false);
	if (c1b_step < 3u) {
		printf("CAM: C1b stopped after c1b_step 2 (IFE_LITE_0 WM0 armed)\n");
		return;
	}

	cam_csid_reset_and_arm_rdi0(csid, true, cam_frame_w, cam_frame_h, false);
	if (c1b_step < 4u) {
		printf("CAM: C1b stopped after c1b_step 3 (CSID_LITE_0 reset)\n");
		return;
	}

	printf("CAM: C1b starting CSID TPG -> RDI0 DMA...\n");
	IOSleep(250);
	cam_wr(csid + CSID_TPG_CTRL, 1u | (1u << 1) | (1u << 2) | (3u << 4) | (0x64u << 8) | (0xau << 20));

	uint32_t b0 = 0, b1 = 0;
	for (unsigned i = 0; i < 50; i++) {
		IOSleep(10);
		b0 = cam_rd(vfe + VFE_BUS_IRQ_STATUS(0));
		b1 = cam_rd(vfe + VFE_BUS_IRQ_STATUS(1));
		if ((b0 & (1u << 5)) || (b1 & 1u)) {
			break;
		}
	}
	cam_wr(csid + CSID_TPG_CTRL, 0u);
	cam_wr(vfe + VFE_BUS_WM0_CFG, 0u);
	sweet_dma_sync_va((const void *)cam_frame_va, bytes);

	cam_log_capture_stats("C1b", vfe, csid, b0, b1, bytes);
	cam_frame_ready = true;

	if (mode >= 1u) {
		cam_stage_c1b2_init(camcc, cci, reset_va, vfe, csid, csiphy, dma_iova);
	}
}

static void
raphael_cam_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t delay_s = 75u, wifi_on = 0, max_step = 6u, skip_pins = 0;
	vm_offset_t reset_va = 0, cci = 0, camcc = 0;

	if (!PE_parse_boot_argn("wifi", &wifi_on, sizeof(wifi_on)) || wifi_on == 0) {
		delay_s = 15u;
	}
	PE_parse_boot_argn("raphael_cam_delay", &delay_s, sizeof(delay_s));
	PE_parse_boot_argn("raphael_cam_step", &max_step, sizeof(max_step));
	PE_parse_boot_argn("raphael_cam_skip_pins", &skip_pins, sizeof(skip_pins));
	for (uint32_t s = 0; s < delay_s; s++) {
		IOSleep(1000);
	}

	printf("CAM: Stage C1a/C1b probe starting (delay=%us step=%u skip_pins=%#x)\n",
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
	if (!cam_clocks_on(&camcc)) {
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

	/* Return sensor reset low cleanly until Stage C1b live-sensor streaming */
	if (reset_va != 0) {
		cam_tlmm_pin_cfg(reset_va, 28, 0, 0, 0, true, false);
	}
	printf("CAM: Stage C1a probe complete\n");
	if (max_step >= 6u) {
		cam_stage_c1b_tpg(camcc, cci, reset_va);
	}
	if (!cam_ctx_ready) {
		return;
	}
	printf("CAM: raphael-cam live control worker ready (ctrl: 1=optical 2=bars 3=AE 10=stream)\n");
	for (;;) {
		uint32_t req = cam_req;
		if (req != 0u) {
			uint32_t cur = cam_exp_reg;
			uint32_t gain = (cur >> 16) & 0xffffu;
			uint32_t exp = cur & 0xffffu;
			if (req == 1u) {
				cam_imx586_capture_once(false, exp, gain, 2u, NULL, false);
			} else if (req == 2u) {
				cam_imx586_capture_once(true, 0x11a0u, 0x0070u, 2u, NULL, false);
			} else if (req == 3u) {
				cam_imx586_capture_ae();
			}
			__asm__ volatile ("dmb ish" : : : "memory");
			cam_req = 0u;
			continue;
		}
		if (cam_streaming != 0u) {
			uint32_t cur = cam_exp_reg;
			uint32_t gain = (cur >> 16) & 0xffffu;
			uint32_t exp = cur & 0xffffu;
			cam_imx586_capture_once(false, exp, gain, 0u, NULL, true);
			IOSleep(10);
			continue;
		}
		IOSleep(20);
	}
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
	cam_reserve_dma_buf();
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
