// SPDX-License-Identifier: GPL-2.0-only
/* Host simulation. Hardware effects of reads, writes, clocks and IRQs need the phone. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t dma_addr_t;
#define U32_MAX UINT32_MAX
#define IS_ALIGNED(v, a) (!((v) & ((a) - 1)))
#define WRITE_ONCE(var, value) ((var) = (value))
#define disable_irq(irq) (irq_disabled = true)
#define cam_phy_restore(c) (assert((c)->rear))
#define device_iommu_mapped(dev) ((dev)->mapped)
typedef int irqreturn_t;
#define BIT(n) (1U << (n))
#define BIT_ULL(n) (1ULL << (n))
#define GENMASK(h, l) ((~0U >> (31 - (h))) & (~0U << (l)))
#define FIELD_GET(m, v) (((v) & (m)) >> __builtin_ctz(m))
#define FIELD_PREP(m, v) (((u32)(v) << __builtin_ctz(m)) & (m))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof(*(a)))
#define lower_32_bits(a) ((u32)(a))
#define V4L2_SUBDEV_FORMAT_ACTIVE 1
#define V4L2_FIELD_NONE 1
#define MEDIA_BUS_FMT_SGRBG10_1X10 0x300a
#define IRQ_HANDLED 1
#define IRQ_NONE 0
#define spin_lock(p) ((void)0)
#define spin_unlock(p) ((void)0)
#define fsleep(us) ((void)0)
#define usleep_range(lo, hi) ((void)0)
#define readl_poll_timeout(p, v, cond, delay, timeout) ((v) = readl(p), (cond) ? 0 : -ETIMEDOUT)
#define dev_info(dev, ...) ((void)sizeof(printf(__VA_ARGS__)))
#define dev_warn_ratelimited(dev, ...) dev_info(dev, __VA_ARGS__)
#define dev_err(dev, ...) dev_info(dev, __VA_ARGS__)
#include "registers.h"

enum vb2_buffer_state { VB2_BUF_STATE_DONE, VB2_BUF_STATE_ERROR };
struct vb2_buffer { u32 dma, timestamp; };
struct cam_buffer {
	struct { struct vb2_buffer vb2_buf; u32 sequence, field; } vbuf;
	struct { struct cam_buffer **head; } list;
};
struct image_format { u32 width, height, code; };
struct v4l2_subdev_format { u32 which; struct image_format format; };
struct i2c_client { int addr; const char *name; };
struct fake_sensor { struct i2c_client *dev; };
struct device { bool mapped, dma_range_map; };
#ifdef TOP0_CC_PLL_PARENT
struct clk_bulk_data { unsigned long *clk; };
#endif
struct exynos7420_cam {
	struct device *dev;
	int last_stop_status;
	uint8_t *top0, *cam0, *pmu, *phy_reset, *flite, *csis, *sysmmu;
	struct cam_buffer *slots[CAM_DMA_SLOTS], *pending;
	struct fake_sensor *sensor;
	struct image_format format;
#ifdef TOP0_CC_PLL_PARENT
	int num_clks;
	struct clk_bulk_data *clks;
#endif
	u32 discard_addr, timestamp, sequence, mmu_ctrl, phy_isolation, phy_resetn;
	uint64_t delivered, discarded, bad_frames;
	int active_slot;
	bool rear, lost_sync, frame_error, queue;
};

enum bank { TOP, CAM, PMU, PHY, FLITE, CSI, MMU, BANKS };
static u32 regs[BANKS][0x5000 / 4];
#define REG(bank, offset) regs[bank][(offset) / 4]
static unsigned int reads, writes, done, rear_check;
static bool rear_dma, cam0_in_use, streaming, prepared, stuck_reset, reject_sensor, stale_format;
static u32 packets;
static int stop_error;
static bool irq_disabled;
static enum vb2_buffer_state result;
static struct exynos7420_cam cam;

#ifdef TOP0_CC_PLL_PARENT
static unsigned long rates[2];
static struct clk_bulk_data rear_clks[] = { { &rates[0] }, { &rates[1] } };
static int clk_refs, clk_error;

static unsigned long clk_get_rate(unsigned long *clk)
{
	return *clk;
}

static int clk_bulk_prepare_enable(int n, struct clk_bulk_data *clks)
{
	assert(n == 2 && clks == rear_clks && !clk_refs);
	assert(reads & BIT(PMU));
	if (clk_error)
		return clk_error;
	clk_refs++;
	return 0;
}

static void clk_bulk_disable_unprepare(int n, struct clk_bulk_data *clks)
{
	assert(n == 2 && clks == rear_clks && clk_refs == 1);
	clk_refs--;
}
#endif

static int bank_of(const void *p)
{
	uintptr_t off = (uintptr_t)p - (uintptr_t)regs;
	assert(off < sizeof(regs) && !(off % 4));
	return off / sizeof(regs[0]);
}

static u32 readl(void *p)
{
	reads |= BIT(bank_of(p));
	if (p == &REG(CSI, CSIS_INTSRC) && streaming)
		return packets;
	return *(u32 *)p;
}

static void writel(u32 val, void *p)
{
	writes |= BIT(bank_of(p));
	if (p == &REG(FLITE, FLITE_CTRL) && val & FLITE_RESET_REQ && !stuck_reset)
		val |= FLITE_RESET_READY;
	if (p == &REG(CSI, CSIS_CTRL) && !stuck_reset)
		val &= ~CSIS_RESET;
	if (p == &REG(CSI, CSIS_INTSRC) || p == &REG(FLITE, FLITE_STATUS))
		*(u32 *)p &= ~val;
	else
		*(u32 *)p = val;
}

#define regmap_read(base, offset, v) ((*(v) = readl((base) + (offset))), 0)
#define regmap_set_bits(base, offset, v) (assert(!cam->rear), 0)
#define atomic_cmpxchg(p, old, new) ((*(p) == (old)) ? (*(p) = (new), (old)) : *(p))
#define atomic_set(p, v) (*(p) = (v))
#define i2c_verify_client(dev) (dev)
#ifndef CAM_MBUS_CODE
#define CAM_MBUS_CODE MEDIA_BUS_FMT_SGRBG10_1X10
#define cam_mbus_code(c) CAM_MBUS_CODE
#endif
#define v4l2_subdev_call(sd, type, func, ...) func()
#define v4l2_subdev_call_state_active(sd, type, func, fmt) func(fmt)
#define v4l2_subdev_enable_streams(sd, pad, mask) enable_sensor()
#define v4l2_subdev_disable_streams(sd, pad, mask) (streaming = false, 0)
#define list_first_entry_or_null(p, type, member) (*(p))
#define list_del(p) (*(p)->head = NULL)
#define vb2_dma_contig_plane_dma_addr(b, plane) ((b)->dma)
#define vb2_queue_error(q) (*(q) = true)
#define ktime_get_ns() (cam->sequence + 10)

static int pre_streamon(void)
{
	assert(!prepared);
	prepared = true;
	return 0;
}

static int post_streamoff(void)
{
	assert(prepared && !streaming);
	prepared = false;
	return stop_error;
}

static int get_fmt(struct v4l2_subdev_format *fmt)
{
	fmt->format = cam.format;
	if (stale_format)
		fmt->format.width++;
	return 0;
}

static int enable_sensor(void)
{
	assert(prepared && (REG(CSI, CSIS_CTRL) & CSIS_ENABLE));
	assert(REG(CSI, CSIS_DPHYCTRL) == (15U << 24 | 0x4000 | 31U));
	if (reject_sensor)
		return -EIO;
	streaming = true;
	return 0;
}

static void vb2_buffer_done(struct vb2_buffer *vb, enum vb2_buffer_state state)
{
	/* A returned address must never be left programmed in either FLITE slot. */
	assert(vb->dma != REG(FLITE, FLITE_DMA_ADDR0));
	assert(vb->dma != REG(FLITE, FLITE_DMA_ADDR1));
	assert(vb->timestamp == cam.sequence + 10);
	result = state;
	done++;
}

#include "functions.h"

static void setup(void)
{
	static struct i2c_client client = { 0x2d, "s5k2p2" };
	static struct fake_sensor sensor = { &client };
	static struct device dev;

	dev = (struct device){};
	irq_disabled = false;

	memset(regs, 0, sizeof(regs));
	reads = writes = done = 0;
	stop_error = 0;
	stuck_reset = reject_sensor = stale_format = false;
	cam0_in_use = streaming = prepared = rear_dma = false;
	packets = CSIS_FS0 | CSIS_FE0;
	cam = (struct exynos7420_cam) {
		.dev = &dev, .top0 = (void *)regs[TOP], .cam0 = (void *)regs[CAM], .pmu = (void *)regs[PMU],
		.csis = (void *)regs[CSI], .flite = (void *)regs[FLITE],
		.phy_reset = (void *)regs[PHY], .sysmmu = (void *)regs[MMU],
		.discard_addr = 0x43000000, .sensor = &sensor, .rear = true,
		.format = { 2664, 1500, CAM_MBUS_CODE }, .active_slot = -1,
	};
	REG(PMU, CAM0_STATUS) = REG(PMU, CAM1_STATUS) = 0x3000f;
	REG(PMU, CAM_M4S4_CTRL) = 1;
	REG(PHY, 0) = 0x1111;
#ifdef TOP0_CC_PLL_PARENT
	clk_refs = clk_error = 0;
	rates[0] = rates[1] = REAR_ACLK_HZ;
	cam.num_clks = 2;
	cam.clks = rear_clks;
	REG(TOP, TOP0_MUX05) = 0x22565200;
#else
	REG(TOP, TOP0_CAM_CON) = BIT(31) | BIT(29) | (115 << 16) | (2 << 8) | 1;
	REG(TOP, TOP0_MUX00) = BIT(20);
	REG(TOP, TOP0_MUX05) = 0x66565200;
#endif
	REG(TOP, TOP0_DIV05) = 0x101300;
	REG(TOP, TOP0_GATE05) = REG(TOP, TOP0_GATE06) = 0xffffffff;
	REG(CAM, CAM0_MUX00) = 0x11111111;
	REG(CAM, CAM0_MUX02) = 0x111111;
	REG(CAM, CAM0_ACLK00) = 0x3f71f1f;
	REG(CAM, CAM0_PCLK00) = 0x17001f;
	REG(CAM, CAM0_PCLK01) = 0xc1f30001;
	REG(CAM, CAM0_SCLK) = 0x1f1;
	REG(CSI, CSIS_VERSION) = 0x9000100d;
	REG(CSI, CSIS_INTMSK) = 0xa55a;
	REG(CSI, CSIS_DPHYCTRL) = 0x4000;
	REG(MMU, 0) = 3;
	REG(MMU, CAM0_MMU_STATUS) = 1;
	REG(MMU, CAM0_MMU_VERSION) = 0x60020014;
}

static void diagnostic(unsigned int stage, int expected)
{
	u32 before[ARRAY_SIZE(regs[CSI])];
	memcpy(before, regs[CSI], sizeof(before));
	rear_check = stage;
	reads = writes = 0;
	bool busy = cam0_in_use;
	assert(cam_rear_check(&cam) == expected);
	assert(!prepared && !streaming && cam0_in_use == busy);
#ifdef TOP0_CC_PLL_PARENT
	assert(!clk_refs);
	if (stage == 1)
		assert(!(reads & (BIT(CAM) | BIT(CSI) | BIT(FLITE) | BIT(MMU))));
#endif
	assert(!memcmp(before, regs[CSI], sizeof(before)));
	assert(!writes || (writes == BIT(CSI) && stage == 3));
	if (!stage || rear_dma || busy)
		assert(!reads);
	if (stage != 4)
		assert(!(reads & (BIT(FLITE) | BIT(MMU))));
	if (stage != 2 && stage != 3)
		assert(!(reads & BIT(CSI)));
}

static void check_stages(void)
{
	setup();
	for (int i = 0; i <= 4; ++i)
		diagnostic(i, 0);
	diagnostic(5, -EINVAL);
	rear_dma = true;
	diagnostic(1, -EINVAL);
	rear_dma = false;
	cam0_in_use = true;
	diagnostic(3, -EBUSY);
	setup();
	REG(PMU, CAM0_STATUS) = 0;
	diagnostic(2, -EIO);
	assert(reads == BIT(PMU));
	setup();
	REG(PHY, 0) &= ~BIT(0);
	diagnostic(3, -EHOSTDOWN);
	assert(!(reads & (BIT(TOP) | BIT(CAM) | BIT(CSI))));
	setup();
#ifdef TOP0_CC_PLL_PARENT
	rates[1] = 24000000;
	diagnostic(4, -EHOSTDOWN);
	assert(!(reads & (BIT(TOP) | BIT(CAM) | BIT(CSI) | BIT(FLITE) | BIT(MMU))));
	setup();
	clk_error = -ETIMEDOUT;
	diagnostic(2, -ETIMEDOUT);
	assert(!(reads & BIT(TOP)));
	setup();
	REG(TOP, TOP0_DIV05) |= BIT(24);
	diagnostic(1, -EHOSTDOWN);
	setup();
	REG(TOP, TOP0_MUX05) = 0x66565200;
#else
	REG(TOP, TOP0_CAM_CON) &= ~BIT(29);
	diagnostic(4, -EHOSTDOWN);
	assert(!(reads & (BIT(CAM) | BIT(FLITE) | BIT(MMU))));
	setup();
	REG(TOP, TOP0_MUX05) = 0x22565200;
#endif
	diagnostic(2, -EHOSTDOWN);
	assert(!(reads & (BIT(CAM) | BIT(CSI))));
	setup();
	REG(TOP, TOP0_DIV_STAT05) = BIT(24);
	diagnostic(4, -EHOSTDOWN);
	for (unsigned lane = 4; lane <= 7; ++lane) {
		setup();
		REG(CAM, CAM0_SCLK) &= ~BIT(lane);
		diagnostic(2, -EHOSTDOWN);
		assert(!(reads & BIT(CSI)));
	}
	setup();
	REG(CAM, CAM0_ACLK00) &= ~BIT(23);
	diagnostic(4, -EHOSTDOWN);
	assert(!(reads & BIT(FLITE)));
	setup();
	REG(FLITE, FLITE_CAPTURE) = FLITE_CAPTURE_ENABLE;
	diagnostic(4, -EBUSY);
	assert(!(reads & BIT(MMU)));
	setup();
	REG(MMU, 0) = 5;
	diagnostic(4, -EBUSY);
	REG(MMU, 0) = 0;
	diagnostic(4, -EBUSY);
	REG(MMU, CAM0_MMU_STATUS) = 0;
	diagnostic(4, 0);
	REG(MMU, CAM0_MMU_VERSION) = 0;
	diagnostic(4, -ENODEV);
	setup();
	assert(cam_rear_mmu_idle(&cam) == 0 && cam.mmu_ctrl == 3);
	/* Readback can match with the downstream path still blocked. */
	assert(cam_set_mmu(&cam, 0) == -ETIMEDOUT);
	cam_restore_mmu(&cam);
	assert(REG(MMU, 0) == 3);
	REG(MMU, CAM0_MMU_STATUS) = 0;
	assert(cam_set_mmu(&cam, 0) == 0);
	assert(cam_set_mmu(&cam, 3) == -ETIMEDOUT);
	setup();
	REG(CSI, CSIS_VERSION) = 0;
	diagnostic(3, -ENODEV);
	setup();
	packets = 0;
	diagnostic(3, -ETIMEDOUT);
	packets = CSIS_FS0 | CSIS_FE0 | BIT(1);
	diagnostic(3, -EIO);
	stop_error = -EBUSY;
	diagnostic(3, -EIO);
	packets = CSIS_FS0 | CSIS_FE0;
	diagnostic(3, -EBUSY);
	stop_error = 0;
	reject_sensor = true;
	diagnostic(3, -EIO);
	stale_format = true;
	diagnostic(3, -EPIPE);
	setup();
	stuck_reset = true;
	diagnostic(3, -ETIMEDOUT);
	assert(cam_flite_reset(&cam) == -ETIMEDOUT);
	assert(!(REG(FLITE, FLITE_CTRL) & (FLITE_RESET_REQ | FLITE_RESET)));
	puts("Receiver simulation: staged checks, 4 lanes, PLL, MMU, busy/timeout/error rollback passed");
}

static void event(u32 flags, u32 slot)
{
	REG(FLITE, FLITE_STATUS) = flags | FLITE_IRQ_PENDING;
	REG(FLITE, FLITE_STATUS3) = slot;
	assert(cam_irq(0, &cam) == IRQ_HANDLED);
}

static void check_queue(void)
{
	struct cam_buffer buffer = {
		.vbuf.vb2_buf.dma = 0x45000000, .list.head = &cam.pending,
	};
	setup();
	cam_slot_queue(&cam, 0);
	cam_slot_queue(&cam, 1);
	assert(REG(FLITE, FLITE_DMA_ADDR0) == cam.discard_addr);
	assert(REG(FLITE, FLITE_DMA_ADDR1) == cam.discard_addr);
	cam.pending = &buffer;
	for (unsigned frame = 0; frame < 100; ++frame) {
		u32 slot = (frame % 2) + 1;
		event(FLITE_IRQ_START, slot);
		event(FLITE_IRQ_END, slot);
		assert(!cam.queue && cam.sequence == frame + 1);
		if (done && !cam.pending && !cam.slots[0] && !cam.slots[1]) {
			assert(result == VB2_BUF_STATE_DONE && buffer.vbuf.sequence == frame);
			cam.pending = &buffer;
		}
	}
	assert(done > 30 && done < 50);
	assert(cam.delivered == done && cam.discarded == 100 - done && !cam.bad_frames);
	printf("Receiver simulation: one input, 100 IRQ pairs, %u returned, %u discard frames\n",
	       done, 100 - done);
	setup();
	cam.pending = &buffer;
	cam_slot_queue(&cam, 0);
	cam_slot_queue(&cam, 1);
	event(FLITE_IRQ_START, 1);
	REG(CSI, CSIS_INTSRC) = BIT(1);
	event(FLITE_IRQ_END | FLITE_IRQ_START, 2);
	assert(done == 1 && result == VB2_BUF_STATE_ERROR && cam.active_slot == 1);
	assert(!cam.delivered && !cam.discarded && cam.bad_frames == 1);
	REG(CSI, CSIS_INTSRC) = BIT(1);
	event(FLITE_IRQ_END, 2);
	assert(!cam.delivered && !cam.discarded && cam.bad_frames == 2);
	for (unsigned int bad = 0; bad <= 3; ++bad) {
		if (bad == 2)
			continue;
		setup();
		cam.pending = &buffer;
		cam_slot_queue(&cam, 0);
		cam_slot_queue(&cam, 1);
		event(FLITE_IRQ_START, 1);
		event(FLITE_IRQ_END | FLITE_IRQ_START, bad);
		assert(cam.lost_sync && cam.queue && !done && cam.slots[0] == &buffer);
		event(FLITE_IRQ_END, 1);
		assert(!done && cam.slots[0] == &buffer);
		assert(!cam.delivered && !cam.discarded && !cam.bad_frames);
	}
	puts("Receiver simulation: coalesced IRQ, frame accounting, CSI error and lost-slot quarantine passed");
}

static void check_dma_safety(void)
{
	const u32 bytes = 5328U * 3000 * 2;
	const dma_addr_t boundary = 1ULL << 32;
	setup();
	assert(!cam_rear_dma_mapping(cam.dev));
	cam.dev->mapped = true;
	diagnostic(4, -EOPNOTSUPP);
	assert(!(reads & (BIT(MMU) | BIT(FLITE))));
	cam.dev->mapped = false;
	cam.dev->dma_range_map = true;
	diagnostic(4, -EOPNOTSUPP);
	assert(!(reads & (BIT(MMU) | BIT(FLITE))));
	assert(!cam_rear_dma_span(0x48000000, 2664 * 1500 * 2));
	assert(!cam_rear_dma_span(boundary - bytes, bytes));
	assert(cam_rear_dma_span(boundary - bytes + 16, bytes) == -ERANGE);
	assert(cam_rear_dma_span(boundary, bytes) == -ERANGE);
	assert(cam_rear_dma_span(UINT64_MAX - 15, bytes) == -ERANGE);
	assert(cam_rear_dma_span(0, bytes) == -EINVAL);
	assert(cam_rear_dma_span(0x48000008, bytes) == -EINVAL);
	assert(cam_rear_dma_span(0x48000000, 0) == -EINVAL);
	assert(cam_rear_dma_span(0x48000000, bytes - 2) == -EINVAL);
	/* Lost LAST_CAPTURE, reset timeout, MMU restore failure, sensor stop
	 * failure, combined failure, and rollback before sensor stream-on. */
	for (int fault = 0; fault <= 6; ++fault) {
		setup();
		prepared = true;
		streaming = fault != 6;
		cam.mmu_ctrl = 3;
		REG(MMU, 0) = 0;
		REG(MMU, CAM0_MMU_STATUS) = fault == 3 ? 0 : 1;
		stuck_reset = fault == 2;
		REG(FLITE, FLITE_CAPTURE) = FLITE_CAPTURE_ENABLE;
		REG(FLITE, FLITE_STATUS2) = fault == 1 || fault == 5 ? 0 : FLITE_LAST_CAPTURE;
		REG(FLITE, FLITE_DMA_SEQ) = 3;
		REG(CSI, CSIS_CTRL) = CSIS_ENABLE;
		stop_error = fault == 4 || fault == 5 ? -EIO : 0;
		cam_hw_stop(&cam, streaming);
		assert(irq_disabled && !prepared && !streaming);
		assert(!REG(FLITE, FLITE_CAPTURE) && !REG(FLITE, FLITE_DMA_SEQ));
		assert(!REG(CSI, CSIS_CTRL) && REG(MMU, 0) == 3);
		assert(!(writes & (BIT(PHY) | BIT(PMU) | BIT(TOP))));
		int expected = !fault || fault == 6 ? 0 : fault == 4 ? -EIO : -ETIMEDOUT;
		assert(cam.last_stop_status == expected);
	}
	puts("Receiver simulation: translated DMA rejection, 32-bit bounds and seven stop paths passed");
}

int main(void)
{
	check_dma_safety();
	check_stages();
	check_queue();
	return 0;
}
