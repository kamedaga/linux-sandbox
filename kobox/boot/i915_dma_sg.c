// SPDX-License-Identifier: GPL-2.0-only
#include <linux/dma-map-ops.h>
#include <linux/memremap.h>
#include <linux/pci.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/xarray.h>

/* i915 consumes a scatterlist of DMA segments. The generic IOMMU mapper
 * tries one naturally aligned IOVA for the whole list. Keep its normal fast
 * path. A large shmem object may still fit as smaller independent mappings
 * when the aperture has no suitably aligned hole for the complete object. */
int __real_iommu_dma_map_sg(struct device *, struct scatterlist *, int,
                            enum dma_data_direction, unsigned long);
void __real_iommu_dma_unmap_sg(struct device *, struct scatterlist *, int,
                               enum dma_data_direction, unsigned long);

struct i915_dma_group {
	struct i915_dma_group *next;
	struct scatterlist *first;
	int entries;
	int mapped;
};

struct i915_dma_groups {
	struct sg_table copy;
	struct i915_dma_group *first;
};

static DEFINE_XARRAY(i915_split_lists);

static void release_groups(struct i915_dma_groups *split, struct device *dev,
			   enum dma_data_direction dir, unsigned long attrs)
{
	while (split->first) {
		struct i915_dma_group *g = split->first;
		split->first = g->next;
		__real_iommu_dma_unmap_sg(dev, g->first, g->entries, dir, attrs);
		kfree(g);
	}
	sg_free_table(&split->copy);
	kfree(split);
}

int __wrap_iommu_dma_map_sg(struct device *dev, struct scatterlist *sg, int nents,
			    enum dma_data_direction dir, unsigned long attrs)
{
	const unsigned long shmem_attrs = DMA_ATTR_SKIP_CPU_SYNC | DMA_ATTR_NO_KERNEL_MAPPING;
	struct scatterlist *entry, *copy, *out;
	struct i915_dma_groups *split;
	struct i915_dma_group *g, **tail;
	unsigned int i;
	int remaining = nents;
	int mapped = __real_iommu_dma_map_sg(dev, sg, nents, dir, attrs);
	int total = 0;

	if (mapped != -ENOMEM || !dev_is_pci(dev) || to_pci_dev(dev)->vendor != PCI_VENDOR_ID_INTEL ||
	    (to_pci_dev(dev)->class >> 16) != PCI_BASE_CLASS_DISPLAY || nents < 2 || dir != DMA_BIDIRECTIONAL ||
	    (attrs & shmem_attrs) != shmem_attrs || !dev_is_dma_coherent(dev))
		return mapped;
	for_each_sg(sg, entry, nents, i) {
		if (entry->offset || !entry->length || !PAGE_ALIGNED(entry->length) ||
		    is_pci_p2pdma_page(sg_page(entry)))
			return mapped;
	}
	split = kzalloc(sizeof(*split), GFP_NOWAIT | __GFP_NOWARN);
	if (!split)
		return mapped;
	if (sg_alloc_table(&split->copy, nents, GFP_NOWAIT | __GFP_NOWARN)) {
		kfree(split);
		return mapped;
	}

	/* Keep each mapper's original list for its matching unmap. Only DMA
	 * addresses and lengths are compacted into the list borrowed by i915. */
	copy = split->copy.sgl;
	for_each_sg(sg, entry, nents, i) {
		sg_set_page(copy, sg_page(entry), entry->length, entry->offset);
		copy = sg_next(copy);
	}
	copy = split->copy.sgl;
	tail = &split->first;
	while (remaining) {
		int entries = remaining == nents ? nents / 2 : remaining;
		g = kzalloc(sizeof(*g), GFP_NOWAIT | __GFP_NOWARN);
		if (!g)
			goto fail;
		/* Fragmentation changes between mappings. Each failed probe is
		 * unwound by the DMA API; halve until one contiguous run fits. */
		for (;;) {
			mapped = __real_iommu_dma_map_sg(dev, copy, entries, dir, attrs);
			if (mapped > 0)
				break;
			if (mapped != -ENOMEM || entries == 1) {
				kfree(g);
				goto fail;
			}
			entries /= 2;
		}
		g->first = copy;
		g->entries = entries;
		g->mapped = mapped;
		*tail = g;
		tail = &g->next;
		if (sg_dma_is_swiotlb(copy))
			goto fail;
		total += mapped;
		remaining -= entries;
		for (i = 0; i < (unsigned int)entries; ++i)
			copy = sg_next(copy);
	}
	if (xa_insert(&i915_split_lists, (unsigned long)sg, split, GFP_NOWAIT))
		goto fail;
	out = sg;
	for (g = split->first; g; g = g->next) {
		for_each_sg(g->first, entry, g->mapped, i) {
			sg_dma_address(out) = sg_dma_address(entry);
			sg_dma_len(out) = sg_dma_len(entry);
			out = sg_next(out);
		}
	}
	for (i = total; i < (unsigned int)nents; ++i) {
		sg_dma_len(out) = 0;
		out = sg_next(out);
	}
	return total;
fail:
	release_groups(split, dev, dir, attrs);
	return -ENOMEM;
}

void __wrap_iommu_dma_unmap_sg(struct device *dev, struct scatterlist *sg, int nents,
			       enum dma_data_direction dir, unsigned long attrs)
{
	struct i915_dma_groups *split = xa_empty(&i915_split_lists) ? NULL :
		xa_erase(&i915_split_lists, (unsigned long)sg);
	if (split)
		release_groups(split, dev, dir, attrs);
	else
		__real_iommu_dma_unmap_sg(dev, sg, nents, dir, attrs);
}
