/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 *	Skb ref helpers.
 *
 */

#ifndef _LINUX_SKBUFF_REF_H
#define _LINUX_SKBUFF_REF_H

#include <linux/skbuff.h>

/**
 * __skb_frag_ref - take an addition reference on a paged fragment.
 * @frag: the paged fragment
 *
 * Takes an additional reference on the paged fragment @frag.
 */
static inline void __skb_frag_ref(skb_frag_t *frag)
{
	get_netmem(skb_frag_netmem(frag));
}

/**
 * skb_frag_ref - take an addition reference on a paged fragment of an skb.
 * @skb: the buffer
 * @f: the fragment offset.
 *
 * Takes an additional reference on the @f'th paged fragment of @skb.
 */
static inline void skb_frag_ref(struct sk_buff *skb, int f)
{
	__skb_frag_ref(&skb_shinfo(skb)->frags[f]);
}

/**
 * skb_frag_try_ref - try to acquire a reference on a paged fragment of an skb
 * @skb: the buffer
 * @f: the fragment offset
 *
 * Like skb_frag_ref(), but acquires page references using
 * try_get_page(), refusing additional references to a page whose refcount is
 * at its limit.
 *
 * Return: True if a reference was acquired, otherwise false.
 */
static __always_inline __must_check bool skb_frag_try_ref(struct sk_buff *skb,
							  int f)
{
	netmem_ref netmem = skb_frag_netmem(&skb_shinfo(skb)->frags[f]);

	if (netmem_is_net_iov(netmem)) {
		get_netmem(netmem);
		return true;
	}
	return try_get_page(netmem_to_page(netmem));
}

bool napi_pp_put_page(netmem_ref netmem);

static inline void skb_page_unref(netmem_ref netmem, bool recycle)
{
#ifdef CONFIG_PAGE_POOL
	if (recycle && napi_pp_put_page(netmem))
		return;
#endif
	put_netmem(netmem);
}

/**
 * __skb_frag_unref - release a reference on a paged fragment.
 * @frag: the paged fragment
 * @recycle: recycle the page if allocated via page_pool
 *
 * Releases a reference on the paged fragment @frag
 * or recycles the page via the page_pool API.
 */
static inline void __skb_frag_unref(skb_frag_t *frag, bool recycle)
{
	skb_page_unref(skb_frag_netmem(frag), recycle);
}

/**
 * skb_frag_unref - release a reference on a paged fragment of an skb.
 * @skb: the buffer
 * @f: the fragment offset
 *
 * Releases a reference on the @f'th paged fragment of @skb.
 */
static inline void skb_frag_unref(struct sk_buff *skb, int f)
{
	struct skb_shared_info *shinfo = skb_shinfo(skb);

	if (!skb_zcopy_managed(skb))
		__skb_frag_unref(&shinfo->frags[f], skb->pp_recycle);
}

/**
 * skb_frags_try_ref - try to acquire references on all paged fragments
 * @skb: the buffer
 *
 * Try to acquire a reference on each paged fragment of @skb using
 * skb_frag_try_ref(). On failure, acquired references are dropped.
 *
 * Must not be used on skbs with managed frag references.
 *
 * Return: True if all references were acquired, otherwise false.
 */
static inline __must_check bool skb_frags_try_ref(struct sk_buff *skb)
{
	int i;

	DEBUG_NET_WARN_ON_ONCE(skb_zcopy_managed(skb));
	for (i = 0; i < skb_shinfo(skb)->nr_frags; i++) {
		if (unlikely(!skb_frag_try_ref(skb, i))) {
			/* The extra references do not own page-pool recycling. */
			while (i--)
				__skb_frag_unref(&skb_shinfo(skb)->frags[i], false);
			return false;
		}
	}
	return true;
}

#endif	/* _LINUX_SKBUFF_REF_H */
