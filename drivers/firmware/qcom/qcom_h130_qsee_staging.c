// SPDX-License-Identifier: GPL-2.0-only

#include <linux/cma.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/mm.h>
#include <linux/of_reserved_mem.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "qcom_h130_qsee_staging.h"

struct qcom_h130_qsee_staging {
	struct device *dev;
	struct cma *cma;
	struct page *pages;
	size_t size;
	dma_addr_t dma_addr;
};

struct qcom_h130_qsee_pool_match {
	const struct reserved_mem *region;
	struct cma *cma;
};

static int qcom_h130_qsee_find_cma(struct cma *cma, void *data)
{
	struct qcom_h130_qsee_pool_match *match = data;
	const struct reserved_mem *region = match->region;

	if (cma_get_base(cma) != region->base ||
	    cma_get_size(cma) != region->size ||
	    strcmp(cma_get_name(cma), region->name))
		return 0;

	match->cma = cma;
	return 1;
}

static struct cma *qcom_h130_qsee_staging_pool(void)
{
	struct qcom_h130_qsee_pool_match match = {};
	const struct reserved_mem *region = NULL;
	struct device_node *node;

	if (!of_machine_is_compatible("eebbk,h130"))
		return NULL;

	node = of_find_node_by_path("/reserved-memory/qseecom-ta");
	if (!node)
		return NULL;

	if (of_device_is_available(node) &&
	    of_device_is_compatible(node, "shared-dma-pool") &&
	    of_property_read_bool(node, "reusable") &&
	    !of_property_read_bool(node, "no-map") &&
	    !of_property_read_bool(node, "linux,cma-default") &&
	    !of_property_read_bool(node, "linux,dma-default"))
		region = of_reserved_mem_lookup(node);
	of_node_put(node);

	if (!region || region->size != SZ_16M ||
	    !IS_ALIGNED(region->base, SZ_4M) ||
	    region->base > SZ_4G - region->size)
		return NULL;

	/* Match the activated CMA area without attaching it to the DMA device. */
	match.region = region;
	cma_for_each_area(qcom_h130_qsee_find_cma, &match);

	return match.cma;
}

static int qcom_h130_qsee_staging_release_pages(struct qcom_h130_qsee_staging *staging)
{
	memzero_explicit(page_address(staging->pages), staging->size);
	if (WARN_ON_ONCE(!cma_release(staging->cma, staging->pages,
				      staging->size >> PAGE_SHIFT)))
		return -EIO;

	return 0;
}

/**
 * qcom_h130_qsee_staging_alloc() - copy an image into the H130 staging pool
 * @dev: actual, initialized DMA endpoint used by the authenticated transport
 * @image: caller-owned kernel buffer containing @len bytes
 * @len: length of @image before page rounding
 * @dma_addr: receives the mapped address on success
 *
 * The caller owns firmware selection, authorization and transfer completion.
 * The returned staging allocation is device-owned until it is freed. The caller
 * must keep @dev's DMA configuration live during that time.
 *
 * Context: Sleepable.
 * Return: An owned allocation on success, or an ERR_PTR on failure.
 */
struct qcom_h130_qsee_staging *
qcom_h130_qsee_staging_alloc(struct device *dev, const void *image, size_t len,
			    dma_addr_t *dma_addr)
{
	struct qcom_h130_qsee_staging *staging;
	struct cma *cma;
	size_t size;
	unsigned int align;
	dma_addr_t addr;
	void *vaddr;
	int ret = -ENOMEM;

	if (!dev || !image || !len || !dma_addr)
		return ERR_PTR(-EINVAL);
	if (len > SZ_16M)
		return ERR_PTR(-E2BIG);

	cma = qcom_h130_qsee_staging_pool();
	if (!cma)
		return ERR_PTR(-ENODEV);

	staging = kzalloc(sizeof(*staging), GFP_KERNEL);
	if (!staging)
		return ERR_PTR(-ENOMEM);

	size = PAGE_ALIGN(len);
	align = min_t(unsigned int, get_order(size), CONFIG_CMA_ALIGNMENT);
	staging->pages = cma_alloc(cma, size >> PAGE_SHIFT, align, false);
	if (!staging->pages)
		goto free_staging;

	staging->cma = cma;
	staging->size = size;
	vaddr = page_address(staging->pages);
	memcpy(vaddr, image, len);
	memset(vaddr + len, 0, size - len);

	/* The stock loader cleans before submission and invalidates on return. */
	addr = dma_map_page(dev, staging->pages, 0, size, DMA_BIDIRECTIONAL);
	if (dma_mapping_error(dev, addr)) {
		ret = -EIO;
		goto release_pages;
	}

	/* Keep the firmware-visible buffer in the reserved physical region. */
	if (addr != page_to_phys(staging->pages)) {
		ret = -ERANGE;
		goto unmap;
	}

	staging->dev = get_device(dev);
	staging->dma_addr = addr;
	*dma_addr = addr;
	return staging;

unmap:
	dma_unmap_page(dev, addr, size, DMA_BIDIRECTIONAL);
release_pages:
	if (qcom_h130_qsee_staging_release_pages(staging))
		ret = -EIO;
free_staging:
	kfree(staging);
	return ERR_PTR(ret);
}

/**
 * qcom_h130_qsee_staging_free() - unmap, scrub and release an H130 staging buffer
 * @staging: allocation returned by qcom_h130_qsee_staging_alloc(), or NULL
 *
 * The caller must have completed or quiesced all firmware accesses before
 * calling this function. This includes any deferred listener completion.
 *
 * Context: Sleepable.
 * Return: 0 on success or if @staging is NULL, or -EIO if CMA rejected release.
 */
int qcom_h130_qsee_staging_free(struct qcom_h130_qsee_staging *staging)
{
	int ret;

	if (!staging)
		return 0;

	dma_unmap_page(staging->dev, staging->dma_addr, staging->size,
		       DMA_BIDIRECTIONAL);
	ret = qcom_h130_qsee_staging_release_pages(staging);
	put_device(staging->dev);
	kfree(staging);

	return ret;
}
