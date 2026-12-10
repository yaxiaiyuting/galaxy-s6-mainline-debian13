// SPDX-License-Identifier: GPL-2.0
/*
 * Logic rehearsal for the exynos_iommu_map_identity() fix.
 *
 * Models the parts of drivers/iommu/exynos-iommu.c that decide the outcome of
 * an identity-map request: the 4096-entry LV1 table (1 MiB sections or an L2
 * page table), iova_to_phys(), lv1set_section()/alloc_lv2entry() including
 * their WARN() sites, and the iommu_map()/iommu_map_nosync() unwinding.
 *
 * It runs the exact loop of the patched exynos_iommu_map_identity() against
 * the exact call sequence seen on the device (enable at boot, DPMS off at
 * 982 s, DPMS on at 1215 s) and shows that the WARNING is gone while the
 * mapping installed by the first call survives.
 *
 * Build: gcc -O2 -o /tmp/iommu_rehearsal /tmp/iommu_rehearsal.c
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef uint32_t u32;
typedef uint32_t sysmmu_pte_t;
typedef uint32_t sysmmu_iova_t;
typedef uint64_t phys_addr_t;
typedef size_t dma_addr_t;

#define SECT_SIZE		(1u << 20)
#define LPAGE_SIZE		(1u << 16)
#define SPAGE_SIZE		(1u << 12)
#define SECT_MASK		(~(phys_addr_t)(SECT_SIZE - 1))
#define SPAGE_MASK		(~(phys_addr_t)(SPAGE_SIZE - 1))
#define NUM_LV1ENTRIES		4096
#define NUM_LV2ENTRIES		(SECT_SIZE / SPAGE_SIZE)
#define SZ_2M			(2u << 20)

#define IOMMU_READ		(1 << 0)
#define IOMMU_WRITE		(1 << 1)
#define EADDRINUSE		98
#define ENODEV			19
#define EBUSY			16

/* entry encodings, same bit layout as the driver (kind in bits 0..1) */
#define K_FAULT			0u
#define K_PAGE			1u
#define K_SECT			2u

#define SECT_SHIFT	20u		/* v5+: phys >> 4 in the entry, simplified */
#define PG_ENT_SHIFT	4u

static sysmmu_pte_t table[NUM_LV1ENTRIES];
static short lv2entcnt[NUM_LV1ENTRIES];

/* a fake L2 table, one per section that needs it */
static sysmmu_pte_t lv2[NUM_LV1ENTRIES][NUM_LV2ENTRIES];

static int warn_count;
static int map_calls;

static u32 sign_phys(phys_addr_t pa) { return (u32)(pa >> PG_ENT_SHIFT); }
static phys_addr_t unsign_phys(u32 e) { return ((phys_addr_t)e) << PG_ENT_SHIFT; }

static bool lv1ent_section(sysmmu_pte_t e) { return (e & 3) == K_SECT; }
static bool lv1ent_page(sysmmu_pte_t e) { return e != 0 && (e & 3) == K_PAGE; }
static bool lv2ent_fault(sysmmu_pte_t e) { return (e & 3) == 0; }
static bool lv2ent_small(sysmmu_pte_t e) { return (e & 2) == 2; }
static bool lv2ent_large(sysmmu_pte_t e) { return (e & 3) == 1; }

static unsigned lv1ent_offset(sysmmu_iova_t iova) { return iova >> 20; }
static unsigned lv2ent_offset(sysmmu_iova_t iova)
{
	return (iova >> 12) & (NUM_LV2ENTRIES - 1);
}

static bool __attribute__((unused)) lv2_is_fault(sysmmu_pte_t e)
{
	return lv2ent_fault(e);
}

static void warn_hit(const char *what, sysmmu_iova_t iova)
{
	warn_count++;
	printf("    !! WARN: %s iova=%#x\n", what, iova);
}

/* drivers/iommu/exynos-iommu.c: exynos_iommu_iova_to_phys() */
static phys_addr_t iova_to_phys(sysmmu_iova_t iova)
{
	sysmmu_pte_t *ent = &table[lv1ent_offset(iova)];

	if (lv1ent_section(*ent))
		return (unsign_phys(*ent) & SECT_MASK) + (iova & (SECT_SIZE - 1));

	if (lv1ent_page(*ent)) {
		sysmmu_pte_t *pent = &lv2[lv1ent_offset(iova)][lv2ent_offset(iova)];

		if (lv2ent_large(*pent))
			return (unsign_phys(*pent) & ((phys_addr_t)~((1u << 12) - 1))) +
			       (iova & ((1u << 12) - 1));
		if (lv2ent_small(*pent))
			return (unsign_phys(*pent) & SPAGE_MASK) + (iova & (SPAGE_SIZE - 1));
	}

	return 0;
}

/* the classification the patched driver does on the LV1 entry itself */
static void classify(phys_addr_t addr, bool *identity, bool *covered)
{
	sysmmu_pte_t e = table[lv1ent_offset((sysmmu_iova_t)addr)];
	unsigned kind = e & 3;

	*identity = (kind == K_SECT) && (unsign_phys(e) & SECT_MASK) == addr;
	/* lv1ent_fault(): ZERO_LV2LINK, kind 0 or kind 3 */
	*covered = !(e == 0 || kind == 0 || kind == 3);
}

/* lv1set_section(): maps a 1 MiB section, WARNs on a duplicate */
static int lv1set_section(unsigned idx, sysmmu_iova_t iova, phys_addr_t paddr)
{
	if (lv1ent_section(table[idx])) {
		warn_hit("Trying mapping on 1MiB@%#x that is mapped", iova);
		return -EADDRINUSE;
	}

	if (lv1ent_page(table[idx])) {
		if (lv2entcnt[idx] != NUM_LV2ENTRIES) {
			warn_hit("Trying mapping on 1MiB@%#x that is mapped (L2 busy)", iova);
			return -EADDRINUSE;
		}
		lv2entcnt[idx] = 0;
	}

	table[idx] = (sign_phys(paddr) & ~0x3u) | K_SECT;
	return 0;
}

/* exynos_iommu_map(): only the 1 MiB section path is exercised here */
static int exynos_iommu_map(sysmmu_iova_t iova, phys_addr_t paddr, size_t size)
{
	unsigned idx = lv1ent_offset(iova);

	map_calls++;

	if (size != SECT_SIZE)
		return -ENODEV;	/* only sections are used by map_identity() */

	return lv1set_section(idx, iova, paddr);
}

/* iommu_map_nosync(): splits the range into pages, unwinds on error */
static int iommu_map(sysmmu_iova_t iova, phys_addr_t paddr, size_t size)
{
	size_t done = 0;

	while (done < size) {
		size_t pgsize = SECT_SIZE;	/* 1 MiB sections at 2 MiB alignment */
		size_t left = size - done;
		int ret;

		if (left < pgsize)
			pgsize = SPAGE_SIZE;	/* only the section path is modelled */
		ret = exynos_iommu_map(iova + done, paddr + done, pgsize);
		if (ret) {
			printf("    iommu_map(%#x..%#x+%#zx) failed: %d (mapped so far %#zx)\n",
			       (unsigned)iova, (unsigned)(iova + done), pgsize, ret, done);
			return ret;	/* the core would unmap `done` here */
		}
		done += pgsize;
	}
	return 0;
}

/* ---- the two implementations under test ------------------------------ */

/* before: drivers/iommu/exynos-iommu.c, pre-fix */
static int map_identity_old(phys_addr_t phys, size_t size)
{
	phys_addr_t start = phys & (phys_addr_t)~((SZ_2M) - 1);
	phys_addr_t end = (phys + size + SZ_2M - 1) & (phys_addr_t)~((SZ_2M) - 1);

	return iommu_map((sysmmu_iova_t)start, (phys_addr_t)start, end - start);
}

/* after: the patched exynos_iommu_map_identity() */
static int map_identity_new(phys_addr_t phys, size_t size, int *mapped_out,
			    int *skipped_out)
{
	phys_addr_t start = phys & (phys_addr_t)~((SZ_2M) - 1);
	phys_addr_t end = (phys + size + SZ_2M - 1) & (phys_addr_t)~((SZ_2M) - 1);
	phys_addr_t addr;
	unsigned int mapped = 0, skipped = 0;
	int ret = 0;

	for (addr = start; addr < end; addr += SECT_SIZE) {
		bool identity, covered;
		int err;

		classify(addr, &identity, &covered);

		if (identity) {
			skipped++;
			continue;
		}

		if (covered) {
			printf("    conflict: %#lx is already in use (entry kind %u)\n",
			       (unsigned long)addr, table[lv1ent_offset((sysmmu_iova_t)addr)] & 3);
			if (!ret)
				ret = -EBUSY;
			continue;
		}

		err = iommu_map((sysmmu_iova_t)addr, addr, SECT_SIZE);
		if (err) {
			if (!ret)
				ret = err;
			continue;
		}
		mapped++;
	}

	*mapped_out = mapped;
	*skipped_out = skipped;
	return ret;
}

/* ---- scenarios -------------------------------------------------------- */

#define BOOT_FB		0xfe000000ul	/* /chosen framebuffer, 16 MiB */
#define BOOT_FB_SIZE	0x01000000u

static void reset(void)
{
	memset(table, 0, sizeof(table));
	memset(lv2, 0, sizeof(lv2));
	for (unsigned i = 0; i < NUM_LV1ENTRIES; i++)
		lv2entcnt[i] = NUM_LV2ENTRIES;
	warn_count = 0;
	map_calls = 0;
}

static void show_pt(void)
{
	unsigned idx = BOOT_FB >> 20;

	printf("    LV1[%u]=%#x (%s) ", idx, table[idx],
	       lv1ent_section(table[idx]) ? "1MiB section" :
	       lv1ent_page(table[idx]) ? "L2 table" : "fault");
	printf("first section PA=%#lx, last section PA=%#lx\n",
	       (unsigned long)iova_to_phys(BOOT_FB),
	       (unsigned long)iova_to_phys(BOOT_FB + BOOT_FB_SIZE - SECT_SIZE));
}

int main(void)
{
	int ret, mapped, skipped;

	printf("=== scenario 1: BOOT kernel (unpatched), first enable + two DPMS cycles ===\n");
	reset();
	printf("  boot: atomic_enable #1\n");
	ret = map_identity_old(BOOT_FB, BOOT_FB_SIZE);
	printf("    ret=%d warns=%d map_calls=%d\n", ret, warn_count, map_calls);
	show_pt();
	printf("  dpms off (982s) -> dpms on (1215s): atomic_enable #2\n");
	ret = map_identity_old(BOOT_FB, BOOT_FB_SIZE);
	printf("    ret=%d warns=%d map_calls=%d   <-- dmesg: -98 + WARNING@1362\n",
	       ret, warn_count, map_calls);
	printf("  second dpms cycle: atomic_enable #3\n");
	warn_count = 0; map_calls = 0;
	ret = map_identity_old(BOOT_FB, BOOT_FB_SIZE);
	printf("    ret=%d warns=%d map_calls=%d\n", ret, warn_count, map_calls);
	show_pt();

	printf("\n=== scenario 2: patched, first enable + two DPMS cycles ===\n");
	reset();
	printf("  boot: atomic_enable #1\n");
	ret = map_identity_new(BOOT_FB, BOOT_FB_SIZE, &mapped, &skipped);
	printf("    ret=%d mapped=%d skipped=%d warns=%d map_calls=%d\n",
	       ret, mapped, skipped, warn_count, map_calls);
	show_pt();
	printf("  dpms off (982s) -> dpms on (1215s): atomic_enable #2\n");
	ret = map_identity_new(BOOT_FB, BOOT_FB_SIZE, &mapped, &skipped);
	printf("    ret=%d mapped=%d skipped=%d warns=%d map_calls=%d\n",
	       ret, mapped, skipped, warn_count, map_calls);
	printf("  second dpms cycle: atomic_enable #3\n");
	ret = map_identity_new(BOOT_FB, BOOT_FB_SIZE, &mapped, &skipped);
	printf("    ret=%d mapped=%d skipped=%d warns=%d map_calls=%d\n",
	       ret, mapped, skipped, warn_count, map_calls);
	show_pt();

	printf("\n=== scenario 3: patched, foreign 4K mapping at the section base ===\n");
	reset();
	table[BOOT_FB >> 20] = sign_phys(0x80000000) | K_PAGE;
	lv2[BOOT_FB >> 20][0] = sign_phys(0x80000000) | (1u << 1);
	lv2entcnt[BOOT_FB >> 20] = NUM_LV2ENTRIES - 1;
	printf("  foreign 4K mapping at %#lx -> %#lx (not identity)\n",
	       (unsigned long)BOOT_FB, (unsigned long)iova_to_phys(BOOT_FB));
	ret = map_identity_new(BOOT_FB, BOOT_FB_SIZE, &mapped, &skipped);
	printf("    ret=%d (expect -EBUSY %d) mapped=%d skipped=%d warns=%d\n",
	       ret, -EBUSY, mapped, skipped, warn_count);
	printf("    foreign mapping untouched: %#lx\n",
	       (unsigned long)iova_to_phys(BOOT_FB));

	printf("\n=== scenario 3b: L2 table with a hole at the section base ===\n");
	reset();
	table[BOOT_FB >> 20] = sign_phys(0x80000000) | K_PAGE;
	lv2entcnt[BOOT_FB >> 20] = NUM_LV2ENTRIES - 1;	/* one 4K page present */
	lv2[BOOT_FB >> 20][128] = sign_phys(0x80080000) | (1u << 1);
	printf("  LV2 has entries, base 4K page is a hole -> iova_to_phys(base)=%#lx\n",
	       (unsigned long)iova_to_phys(BOOT_FB));
	ret = map_identity_new(BOOT_FB, BOOT_FB_SIZE, &mapped, &skipped);
	printf("    ret=%d mapped=%d skipped=%d warns=%d   <-- -EBUSY, no WARN\n",
	       ret, mapped, skipped, warn_count);

	printf("\n=== scenario 4: patched, range half mapped by an earlier smaller call ===\n");
	reset();
	ret = map_identity_new(BOOT_FB, 8 * 1024 * 1024, &mapped, &skipped);
	printf("  first call, 8 MiB: ret=%d mapped=%d skipped=%d\n", ret, mapped, skipped);
	ret = map_identity_new(BOOT_FB, BOOT_FB_SIZE, &mapped, &skipped);
	printf("  second call, 16 MiB: ret=%d mapped=%d skipped=%d warns=%d map_calls=%d\n",
	       ret, mapped, skipped, warn_count, map_calls);
	show_pt();

	printf("\n=== summary ===\n");
	printf("  old: every enable after the first => -EADDRINUSE + 1 WARNING\n");
	printf("  new: enable N>1 => 0 new mappings, all sections skipped, 0 WARNING\n");
	printf("  new: foreign section/L2 table => -EBUSY, foreign mapping untouched, 0 WARNING\n");

	return 0;
}
