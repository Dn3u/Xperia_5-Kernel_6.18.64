/* SPDX-License-Identifier: GPL-2.0-only */
/* Protected non-pixel buffers for the Bahamut Iris encoder. */

#include <dt-bindings/firmware/qcom,scm.h>
#include <linux/bitmap.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/highmem.h>
#include <linux/io-pgtable.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>

#define TEST_SIZE SZ_256K
#define ARP_SLOTS 16
#define TEST_IOVA ((unsigned long)SZ_16M)
#define TABLE_PAGES 16
#define TEST_COMPAT "sony,bahamut-vpu-nonpixel"
#define TEST_SID 0x2304
#define TEST_MASK 0x60
#define HOST_MASK BIT_ULL(QCOM_SCM_VMID_HLOS)

struct test_block {
	struct page *pages;
	u64 owners;
	size_t size;
	const char *name;
};

struct table_pool {
	void *base;
	unsigned long used;
	unsigned int allocations;
	bool invalid_free;
};

static DEFINE_MUTEX(test_lock);
static struct arm_smmu_domain *test_domain;
static struct table_pool test_pool;
static bool context_live;
static struct device *arp_device;
static bool arp_domain_ready;

struct arp_slot {
	struct test_block block;
	const void *session;
	bool mapped;
	bool retired;
	bool quiesced;
	bool unmap_failed;
};

static struct arp_slot arp_slots[ARP_SLOTS];
static struct test_block table_block = { .size = TABLE_PAGES * PAGE_SIZE, .name = "tables" };

static const struct qcom_scm_vmperm data_perms[] = {
	{ .vmid = QCOM_SCM_VMID_CP_NON_PIXEL, .perm = QCOM_SCM_PERM_RW },
};

static const struct qcom_scm_vmperm table_perms[] = {
	{ .vmid = QCOM_SCM_VMID_HLOS, .perm = QCOM_SCM_PERM_RW },
	{ .vmid = QCOM_SCM_VMID_CP_NON_PIXEL, .perm = QCOM_SCM_PERM_READ },
};

static const struct qcom_scm_vmperm host_perms = {
	.vmid = QCOM_SCM_VMID_HLOS, .perm = QCOM_SCM_PERM_RWX,
};

static int grant_block(struct test_block *block, const struct qcom_scm_vmperm *perms,
		       unsigned int count)
{
	phys_addr_t address;
	int ret;

	block->pages = alloc_pages(GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN,
				   get_order(block->size));
	if (!block->pages)
		return -ENOMEM;

	address = page_to_phys(block->pages);
	block->owners = HOST_MASK;
	ret = qcom_scm_assign_mem(address, block->size, &block->owners, perms, count);
	return ret;
}

static int release_block(struct test_block *block)
{
	unsigned int i;
	int ret;

	if (!block->pages)
		return 0;

	if (block->owners != HOST_MASK) {
		ret = qcom_scm_assign_mem(page_to_phys(block->pages), block->size,
					  &block->owners, &host_perms, 1);
		if (ret) {
			pr_err("x5-persist-smmu: retaining %s pages\n", block->name);
			return ret;
		}
	}

	for (i = 0; i < block->size / PAGE_SIZE; i++)
		clear_highpage(block->pages + i);
	__free_pages(block->pages, get_order(block->size));
	block->pages = NULL;
	return 0;
}

static void *alloc_table(void *cookie, size_t size, gfp_t gfp)
{
	struct table_pool *pool = &test_pool;
	unsigned int slot = find_first_zero_bit(&pool->used, TABLE_PAGES);
	void *table;

	if (size > PAGE_SIZE || slot == TABLE_PAGES)
		return NULL;

	__set_bit(slot, &pool->used);
	table = pool->base + slot * PAGE_SIZE;
	memset(table, 0, PAGE_SIZE);
	pool->allocations++;
	return table;
}

static void free_table(void *cookie, void *pages, size_t size)
{
	struct table_pool *pool = &test_pool;
	unsigned long offset = (unsigned long)pages - (unsigned long)pool->base;

	if (offset >= table_block.size || !PAGE_ALIGNED(offset) ||
	    !__test_and_clear_bit(offset / PAGE_SIZE, &pool->used))
		pool->invalid_free = true;
}

static int test_configure_tables(struct arm_smmu_domain *domain,
				 struct io_pgtable_cfg *cfg, enum io_pgtable_fmt fmt)
{
	if (domain != READ_ONCE(test_domain))
		return 0;
	if (!cfg->coherent_walk || fmt != ARM_64_LPAE_S1 || !(cfg->pgsize_bitmap & SZ_4K))
		return -EOPNOTSUPP;

	cfg->pgsize_bitmap = SZ_4K;
	cfg->ias = min(cfg->ias, 32U);
	cfg->oas = min(cfg->oas, 40U);
	cfg->alloc = alloc_table;
	cfg->free = free_table;
	return 0;
}

static int test_check_stream(struct device *dev, struct arm_smmu_domain *domain,
			     bool attached)
{
	struct arm_smmu_master_cfg *master = dev_iommu_priv_get(dev);
	struct arm_smmu_device *smmu = master->smmu;
	int slot = master->smendx[0];
	u8 cb = domain->cfg.cbndx;
	phys_addr_t pool = page_to_phys(table_block.pages);
	u32 s2cr, smr, mask, sctlr;
	u64 ttbr;
	bool valid;
	int ret;

	if (slot < 0 || slot >= smmu->num_mapping_groups || !smmu->smrs)
		return -ENODEV;

	ret = arm_smmu_rpm_get(smmu);
	if (ret < 0)
		return ret;

	mutex_lock(&smmu->stream_map_mutex);
	s2cr = arm_smmu_gr0_read(smmu, ARM_SMMU_GR0_S2CR(slot));
	smr = arm_smmu_gr0_read(smmu, ARM_SMMU_GR0_SMR(slot));
	if (smmu->features & ARM_SMMU_FEAT_EXIDS) {
		valid = s2cr & ARM_SMMU_S2CR_EXIDVALID;
	} else {
		valid = smr & ARM_SMMU_SMR_VALID;
		smr &= ~ARM_SMMU_SMR_VALID;
	}
	mutex_unlock(&smmu->stream_map_mutex);
	mask = FIELD_GET(ARM_SMMU_SMR_MASK, smr);
	if (!valid || FIELD_GET(ARM_SMMU_SMR_ID, smr) != TEST_SID || mask != TEST_MASK) {
		ret = -EIO;
		goto put;
	}

	if (!attached) {
		if (FIELD_GET(ARM_SMMU_S2CR_TYPE, s2cr) != S2CR_TYPE_FAULT)
			ret = -EIO;
		goto put;
	}

	sctlr = arm_smmu_cb_read(smmu, cb, ARM_SMMU_CB_SCTLR);
	ttbr = arm_smmu_cb_readq(smmu, cb, ARM_SMMU_CB_TTBR0) & GENMASK_ULL(47, PAGE_SHIFT);
	if (FIELD_GET(ARM_SMMU_S2CR_TYPE, s2cr) != S2CR_TYPE_TRANS ||
	    FIELD_GET(ARM_SMMU_S2CR_CBNDX, s2cr) != cb || !(sctlr & ARM_SMMU_SCTLR_M) ||
	    ttbr < pool || ttbr >= pool + table_block.size) {
		ret = -EIO;
		goto put;
	}

put:
	if (ret)
		pr_err("x5-persist-smmu: stream readback failed SMR=%#x S2CR=%#x\n", smr, s2cr);
	arm_smmu_rpm_put(smmu);
	return ret;
}

int x5_iris_arp_alloc(struct device *iris, const void *session, size_t size, dma_addr_t *iova);
void x5_iris_arp_free(dma_addr_t iova);
void x5_iris_arp_session_end(const void *session, bool confirmed);
void x5_iris_arp_firmware_stopped(struct device *iris);

static bool is_bahamut_iris(struct device *dev)
{
	return of_machine_is_compatible("sony,bahamut-generic") &&
	       of_device_is_compatible(dev->of_node, "qcom,sm8150-iris");
}

static int arp_platform_probe(struct platform_device *pdev)
{
	if (!of_machine_is_compatible("sony,bahamut-generic") || !qcom_scm_is_available())
		return -ENODEV;
	return 0;
}

static const struct of_device_id arp_of_match[] = {
	{ .compatible = TEST_COMPAT },
	{ }
};

static struct platform_driver test_platform_driver = {
	.probe = arp_platform_probe,
	.driver_managed_dma = true,
	.driver = {
		.name = "bahamut-vpu-nonpixel",
		.of_match_table = arp_of_match,
		.suppress_bind_attrs = true,
	},
};

static int arp_detach(void)
{
	struct iommu_domain *domain;
	int ret;

	arp_domain_ready = false;
	if (test_domain) {
		domain = &test_domain->domain;
		if (iommu_get_domain_for_dev(arp_device) == domain)
			iommu_detach_device(domain, arp_device);
		if (iommu_get_domain_for_dev(arp_device) == domain)
			return -EBUSY;
		if (context_live) {
			ret = test_check_stream(arp_device, test_domain, false);
			if (ret)
				return ret;
		}

		iommu_domain_free(domain);
		if (context_live)
			return -EIO;
		WRITE_ONCE(test_domain, NULL);
		iommu_device_release_dma_owner(arp_device);
		put_device(arp_device);
		arp_device = NULL;
	}

	if (test_pool.used || test_pool.invalid_free)
		return -EIO;

	return release_block(&table_block);
}

static int arp_attach(void)
{
	struct iommu_fwspec *fwspec;
	struct iommu_domain *domain;
	struct platform_device *pdev;
	struct device_node *node;
	struct device *dev;
	int ret;

	node = of_find_compatible_node(NULL, NULL, TEST_COMPAT);
	if (!node)
		return -EOPNOTSUPP;

	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -ENODEV;

	dev = &pdev->dev;
	device_lock(dev);
	fwspec = dev_iommu_fwspec_get(dev);
	if (dev->driver != &test_platform_driver.driver || !fwspec || fwspec->num_ids != 1 ||
	    !of_device_is_compatible(to_of_node(fwspec->iommu_fwnode), "qcom,sm8150-smmu-500") ||
	    fwspec->ids[0] != (FIELD_PREP(ARM_SMMU_SMR_ID, TEST_SID) |
			       FIELD_PREP(ARM_SMMU_SMR_MASK, TEST_MASK))) {
		ret = -ENODEV;
		goto unlock;
	}

	ret = arp_detach();
	if (ret)
		goto unlock;

	ret = grant_block(&table_block, table_perms, ARRAY_SIZE(table_perms));
	if (ret)
		goto cleanup_tables;

	test_pool = (struct table_pool){ .base = page_address(table_block.pages) };
	ret = iommu_device_claim_dma_owner(dev, &test_pool);
	if (ret)
		goto cleanup_tables;

	domain = iommu_paging_domain_alloc(dev);
	if (IS_ERR(domain)) {
		ret = PTR_ERR(domain);
		iommu_device_release_dma_owner(dev);
		goto cleanup_tables;
	}

	arp_device = get_device(dev);
	WRITE_ONCE(test_domain, to_smmu_domain(domain));
	ret = iommu_attach_device(domain, dev);
	if (!ret)
		ret = test_check_stream(dev, test_domain, true);
	if (ret)
		goto cleanup_tables;

	arp_domain_ready = true;
	goto unlock;

cleanup_tables:
	if (arp_detach())
		pr_err("x5-persist-smmu: retaining failed domain setup\n");
unlock:
	device_unlock(dev);
	put_device(dev);
	return ret;
}

static unsigned long slot_iova(unsigned int index)
{
	return TEST_IOVA + index * TEST_SIZE;
}

static void arp_reclaim(void)
{
	bool remaining = false;
	unsigned int i;

	for (i = 0; i < ARP_SLOTS; i++) {
		struct arp_slot *slot = &arp_slots[i];

		if (!slot->block.pages)
			continue;

		if (slot->retired && slot->quiesced && !slot->unmap_failed) {
			if (slot->mapped) {
				if (iommu_unmap(&test_domain->domain, slot_iova(i), TEST_SIZE) != TEST_SIZE) {
					/*
					 * Keep the pages on an incomplete unmap. A later
					 * attempt cannot infer which translations survived.
					 */
					slot->unmap_failed = true;
					remaining = true;
					continue;
				}
				slot->mapped = false;
			}
			if (!release_block(&slot->block))
				continue;
		}

		remaining = true;
	}

	if (!remaining && (test_domain || table_block.pages) && arp_detach())
		pr_err("x5-persist-smmu: ARP domain teardown deferred\n");
}

int x5_iris_arp_alloc(struct device *iris, const void *session, size_t size, dma_addr_t *iova)
{
	struct arp_slot *slot;
	unsigned int index;
	int ret;

	if (!is_bahamut_iris(iris))
		return -EOPNOTSUPP;
	if (!size || size > TEST_SIZE)
		return -E2BIG;

	mutex_lock(&test_lock);
	for (index = 0; index < ARP_SLOTS; index++)
		if (!arp_slots[index].block.pages)
			break;
	if (index == ARP_SLOTS) {
		ret = -ENOSPC;
		goto unlock;
	}

	if (!arp_domain_ready) {
		ret = arp_attach();
		if (ret)
			goto unlock;
	}

	slot = &arp_slots[index];
	*slot = (struct arp_slot){ .block = { .size = TEST_SIZE, .name = "data" },
				  .session = session };
	ret = grant_block(&slot->block, data_perms, ARRAY_SIZE(data_perms));
	if (!ret)
		ret = iommu_map(&test_domain->domain, slot_iova(index), page_to_phys(slot->block.pages),
				TEST_SIZE, IOMMU_READ | IOMMU_WRITE | IOMMU_NOEXEC, GFP_KERNEL);
	if (ret) {
		slot->session = NULL;
		slot->retired = true;
		slot->quiesced = true;
		arp_reclaim();
		goto unlock;
	}

	slot->mapped = true;
	*iova = slot_iova(index);
unlock:
	mutex_unlock(&test_lock);
	return ret;
}

void x5_iris_arp_free(dma_addr_t iova)
{
	unsigned int index;
	struct arp_slot *slot;

	if (iova < TEST_IOVA || iova >= slot_iova(ARP_SLOTS) || (iova - TEST_IOVA) % TEST_SIZE)
		return;

	index = (iova - TEST_IOVA) / TEST_SIZE;
	mutex_lock(&test_lock);
	slot = &arp_slots[index];
	slot->retired = true;
	arp_reclaim();
	mutex_unlock(&test_lock);
}

void x5_iris_arp_session_end(const void *session, bool confirmed)
{
	unsigned int i;

	mutex_lock(&test_lock);
	for (i = 0; i < ARP_SLOTS; i++) {
		if (arp_slots[i].session != session)
			continue;

		arp_slots[i].session = NULL;
		arp_slots[i].quiesced |= confirmed;
	}
	arp_reclaim();
	mutex_unlock(&test_lock);
}

void x5_iris_arp_firmware_stopped(struct device *iris)
{
	unsigned int i;

	if (!is_bahamut_iris(iris))
		return;

	mutex_lock(&test_lock);
	for (i = 0; i < ARP_SLOTS; i++)
		arp_slots[i].quiesced = true;
	arp_reclaim();
	mutex_unlock(&test_lock);
}
