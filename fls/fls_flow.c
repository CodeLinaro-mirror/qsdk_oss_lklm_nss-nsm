/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: ISC
 */

#include <linux/types.h>
#include <linux/workqueue.h>
#include <net/netfilter/nf_conntrack_core.h>
#include <net/netfilter/nf_conntrack_l4proto.h>
#include <net/netfilter/nf_conntrack_expect.h>
#include <net/netfilter/nf_conntrack_helper.h>
#include <net/netfilter/nf_conntrack_acct.h>
#include <net/netfilter/nf_conntrack_zones.h>
#include <net/netfilter/nf_conntrack_timestamp.h>
#include <linux/list_nulls.h>
#include <linux/rculist_nulls.h>
#ifdef FLS_ECM_CLASSIFIER_EMESH_ENABLE
#include <ecm_classifier_emesh_public.h>
#endif
#include "fls_compat.h"
#include "fls_flow.h"
#include "fls_chardev.h"
#include "fls_debug.h"

atomic_t fls_flow_work_active = ATOMIC_INIT(0);
struct delayed_work fls_flow_work;
struct workqueue_struct *fls_flow_workqueue;
unsigned int bucket;

/*
 * fls_flow_get_neigh_ipv4
 *	Returns neighbor reference for a given IPV4 address
 */
static struct neighbour *fls_flow_get_neigh_ipv4(uint32_t ip_addr)
{
	struct neighbour *neigh;
	struct rtable *rt;
	struct dst_entry *dst;

	/*
	 * search for route entry
	 */
	rt = fls_ip_route_output(&init_net, ip_addr, 0, 0, 0);
	if (IS_ERR(rt)) {
		return NULL;
	}

	dst = (struct dst_entry *)rt;

	/*
	 * neighbour lookup using IP address in the neighor table
	 */
	neigh = dst_neigh_lookup(dst, &ip_addr);
	if (likely(neigh)) {
		goto out;
	}

	/*
	 * neighbour lookup using IP address, device in the arp table
	 */
	neigh = neigh_lookup(&arp_tbl, &ip_addr, dst->dev);
out:

	dst_release(dst);
	return neigh;
}

/*
 * fls_flow_get_macaddr_ipv4()
 * 	Return the hardware (MAC) address of the given IPv4 address, if any.
 */
static int fls_flow_get_macaddr_ipv4(uint32_t ip_addr, uint8_t *mac_addr)
{
	struct neighbour *neigh;

	/*
	 * handle multicast IP address seperately
	 */
	if (ipv4_is_multicast(ip_addr)) {
		FLS_INFO("no support for mulicast clients IP:0x%x\n", ip_addr);
		return -EINVAL;
	}

	/*
	 * retrieve the neighbour
	 */
	neigh = fls_flow_get_neigh_ipv4(ip_addr);
	if (!neigh) {
		FLS_TRACE("neighbour lookup failed for IP:0x%x\n", ip_addr);
		return -ENODEV;
	}

	if ((neigh->nud_state & NUD_VALID) == 0) {
		FLS_TRACE("neighbour state is invalid for IP:0x%x\n", ip_addr);
		goto fail;
	}

	if (!neigh->dev) {
		FLS_TRACE("neighbour device not found for IP:0x%x\n", ip_addr);
		goto fail;
	}

	if (is_multicast_ether_addr(neigh->ha)) {
		FLS_TRACE( "neighbour MAC address is multicast or broadcast\n");
		goto fail;
	}

	ether_addr_copy(mac_addr, neigh->ha);
	neigh_release(neigh);
	return 0;
fail:

	neigh_release(neigh);
	return -ENODEV;
}

/*
 * fls_flow_get_neigh_ipv6()
 *	Returns neighbor reference for a given IPV6 address
 */
static struct neighbour *fls_flow_get_neigh_ipv6(uint32_t ip_addr[4])
{
	struct neighbour *neigh;
	struct dst_entry *dst;
	struct rt6_info *rt;
	struct in6_addr daddr;

	daddr.in6_u.u6_addr32[0] = ip_addr[0];
	daddr.in6_u.u6_addr32[1] = ip_addr[1];
	daddr.in6_u.u6_addr32[2] = ip_addr[2];
	daddr.in6_u.u6_addr32[3] = ip_addr[3];
	rt = rt6_lookup(&init_net, &daddr, NULL, 0, NULL, 0);
	if (!rt) {
		return NULL;
	}

	dst = (struct dst_entry *)rt;

	/*
	 * neighbour lookup using IP address in the neighbor table
	 */
	neigh = dst_neigh_lookup(dst, ip_addr);
	dst_release(dst);

	return neigh;
}

/*
 * fls_flow_get_macaddr_ipv6
 * 	Return the hardware (MAC) address of the given ipv6 address, if any.
 */
static int fls_flow_get_macaddr_ipv6(uint32_t ip_addr[4], uint8_t mac_addr[])
{
	struct neighbour *neigh;
	struct in6_addr addr;

	/*
	 * Convert from host to network order
	 */
	addr.s6_addr32[0] = ip_addr[0];
	addr.s6_addr32[1] = ip_addr[1];
	addr.s6_addr32[2] = ip_addr[2];
	addr.s6_addr32[3] = ip_addr[3];
	if (ipv6_addr_is_multicast(&addr)) {
		FLS_INFO("no support for mulicast clients %pI6c\n", ip_addr);
		return -EINVAL;
	}

	/*
	 * retrieve the neighbour
	 */
	neigh = fls_flow_get_neigh_ipv6(ip_addr);
	if (!neigh) {
		FLS_TRACE("neighbour lookup failed for %pI6c\n", ip_addr);
		return -ENODEV;
	}

	if ((neigh->nud_state & NUD_VALID) == 0) {
		FLS_TRACE("neighbour state is invalid for %pI6c\n", ip_addr);
		goto fail;
	}

	if (!neigh->dev) {
		FLS_TRACE("neighbour device not found for %pI6c\n", ip_addr);
		goto fail;
	}

	if (is_multicast_ether_addr(neigh->ha)) {
		FLS_TRACE("neighbour MAC address is multicast or broadcast\n");
		goto fail;
	}

	ether_addr_copy(mac_addr, neigh->ha);
	neigh_release(neigh);
	return 0;
fail:

	neigh_release(neigh);
	return -ENODEV;
}

/*
 * fls_flow_print_udp_clf_flow
 *	Print characteristics of singular udp_clf flow
 */
static void fls_flow_print_udp_clf_flow(struct fls_flow_udp_clf *udp_clf_flow)
{
	if (udp_clf_flow->ip_version == 4) {
		FLS_TRACE("\nsrc=%pI4 dst=%pI4 ",
			&udp_clf_flow->src_ip_addr[0], &udp_clf_flow->dst_ip_addr[0]);
	} else {
		FLS_TRACE("\nsrc=%pI6 dst=%pI6 ",
			&udp_clf_flow->src_ip_addr, &udp_clf_flow->dst_ip_addr);
	}
	FLS_TRACE("sport=%hu dport=%hu org_dscp=%hu ret_dscp=%hu\n protocol=%u org_bytes=%u ret_bytes=%u \n is_src_wiphy=%d is_dst_wiphy=%d \n",
		ntohs(udp_clf_flow->src_port), ntohs(udp_clf_flow->dst_port),
		ntohs(udp_clf_flow->org_dscp), ntohs(udp_clf_flow->ret_dscp),
		udp_clf_flow->proto,
		udp_clf_flow->org_bytes,
		udp_clf_flow->ret_bytes,
		udp_clf_flow->is_src_wiphy,
		udp_clf_flow->is_dst_wiphy);
}

/*
 * fls_flow_print_tm_flow;
 *	Print characteristics of singular tm flow
 */
static void fls_flow_print_tm_flow(struct fls_flow_tm *tm_flow)
{
	if (tm_flow->ip_version == 4) {
		FLS_TRACE("\nsrc=%pI4 dst=%pI4 ",
			&tm_flow->src_ip_addr[0], &tm_flow->dst_ip_addr[0]);
	} else {
		FLS_TRACE("\nsrc=%pI6 dst=%pI6 ",
			&tm_flow->src_ip_addr, &tm_flow->dst_ip_addr);
	}
	FLS_TRACE("sport=%hu dport=%hu src_mac_addr=%pM dst_mac_addr=%pM\n protocol=%u org_bytes=%u org_pkts=%u ret_bytes=%u ret_pkts=%u\n",
		tm_flow->src_port, tm_flow->dst_port,
		tm_flow->src_mac_addr, tm_flow->dst_mac_addr,
		tm_flow->proto,
		tm_flow->org_bytes, tm_flow->org_pkts,
		tm_flow->ret_bytes, tm_flow->ret_pkts);
}

/*
 * fls_flow_fill_udp_clf_flow
 *	Fill one flow message to be sent to udp_clf via character device
 */
static int fls_flow_fill_udp_clf_flow(struct nf_conn *ct, struct nf_conntrack_tuple *tuple, const struct nf_conntrack_l4proto *l4proto, struct nf_conn_acct *ct_acct, struct fls_flow_udp_clf *udp_clf_flow)
{
	int ret = 1;

	if (!ct || !tuple || !l4proto) {
		FLS_WARN("Invalid parameters passed to fls_flow_fill_udp_clf_flow");
		return 0;
	}

	switch (tuple->src.l3num) {
	case NFPROTO_IPV4:
		udp_clf_flow->src_ip_addr[0] = tuple->src.u3.ip;
		udp_clf_flow->dst_ip_addr[0] = tuple->dst.u3.ip;
		udp_clf_flow->ip_version = 4;
		break;

	case NFPROTO_IPV6:
		memcpy(udp_clf_flow->src_ip_addr, &tuple->src.u3.ip6, sizeof(uint32_t) * 4);
		memcpy(udp_clf_flow->dst_ip_addr, &tuple->dst.u3.ip6, sizeof(uint32_t) * 4);
		udp_clf_flow->ip_version = 6;
		break;
	default:
		break;
	}

#ifdef FLS_ECM_CLASSIFIER_EMESH_ENABLE
	if (!nf_ct_is_confirmed(ct) || nf_ct_is_dying(ct)) {
		return 0;
	}

	ret = ecm_classifier_emesh_sawf_get_connection_info(ct, &udp_clf_flow->org_dscp, &udp_clf_flow->ret_dscp,
			&udp_clf_flow->is_src_wiphy, &udp_clf_flow->is_dst_wiphy);
#endif
	if (!ret) {
		FLS_TRACE("FLS_UDP_CLF no connection info for flow message\n");
		return 0;
	}

	udp_clf_flow->src_port = tuple->src.u.udp.port;
	udp_clf_flow->dst_port = tuple->dst.u.udp.port;

	udp_clf_flow->org_bytes = atomic64_read(&ct_acct->counter[IP_CT_DIR_ORIGINAL].bytes);
	udp_clf_flow->ret_bytes = atomic64_read(&ct_acct->counter[IP_CT_DIR_REPLY].bytes);
	udp_clf_flow->proto = l4proto->l4proto;
	udp_clf_flow->flags = 0;
	fls_flow_print_udp_clf_flow(udp_clf_flow);

	return 1;
}

/*
 * fls_flow_fill_tm_flow
 *	Fill one flow message to be sent to FLS CMN via character device
 */
static int fls_flow_fill_tm_flow(struct nf_conn *ct, struct nf_conntrack_tuple *tuple, const struct nf_conntrack_l4proto *l4proto, struct nf_conn_acct *ct_acct, struct fls_flow_tm *tm_flow)
{
	if (!ct || !tuple || !l4proto) {
		FLS_WARN("Invalid parameters passed to fls_flow_fill_tm_flow");
		return 0;
	}

	switch (tuple->src.l3num) {
	case NFPROTO_IPV4:
		tm_flow->src_ip_addr[0] = tuple->src.u3.ip;
		tm_flow->dst_ip_addr[0] = tuple->dst.u3.ip;
		/*
		 * If we fail to get mac fill with 0 to avoid unexpected behavior
		 */
		if (fls_flow_get_macaddr_ipv4(tm_flow->src_ip_addr[0], tm_flow->src_mac_addr)) {
			memset(tm_flow->src_mac_addr, 0, sizeof(tm_flow->src_mac_addr));
		}
		if (fls_flow_get_macaddr_ipv4(tm_flow->dst_ip_addr[0], tm_flow->dst_mac_addr)) {
			memset(tm_flow->dst_mac_addr, 0, sizeof(tm_flow->dst_mac_addr));
		}
		tm_flow->ip_version = 4;
		memset(tm_flow->src_if, 0, IFNAMSIZ);
		memset(tm_flow->dst_if, 0, IFNAMSIZ);
#ifdef FLS_ECM_CLASSIFIER_EMESH_ENABLE
		ecm_classifier_emesh_sawf_get_iface_names_ipv4(ct, tm_flow->src_if, tm_flow->dst_if);
#endif
		break;
	case NFPROTO_IPV6:
		memcpy(tm_flow->src_ip_addr, &tuple->src.u3.ip6, sizeof(uint32_t) * 4);
		memcpy(tm_flow->dst_ip_addr, &tuple->dst.u3.ip6, sizeof(uint32_t) * 4);
		/*
		 * If we fail to get mac fill with 0 to avoid unexpected behavior
		 */
		if (fls_flow_get_macaddr_ipv6(tm_flow->src_ip_addr, tm_flow->src_mac_addr)) {
			memset(tm_flow->src_mac_addr, 0, sizeof(tm_flow->src_mac_addr));
		}
		if (fls_flow_get_macaddr_ipv6(tm_flow->dst_ip_addr, tm_flow->dst_mac_addr)) {
			memset(tm_flow->dst_mac_addr, 0, sizeof(tm_flow->dst_mac_addr));
		}
		tm_flow->ip_version = 6;
		memset(tm_flow->src_if, 0, IFNAMSIZ);
		memset(tm_flow->dst_if, 0, IFNAMSIZ);
#ifdef FLS_ECM_CLASSIFIER_EMESH_ENABLE
		ecm_classifier_emesh_sawf_get_iface_names_ipv6(ct, tm_flow->src_if, tm_flow->dst_if);
#endif
		break;
	default:
		break;
	}

	switch (l4proto->l4proto) {
	case IPPROTO_TCP:
		tm_flow->src_port = tuple->src.u.tcp.port;
		tm_flow->dst_port = tuple->dst.u.tcp.port;
		break;
	case IPPROTO_UDP:
		tm_flow->src_port = tuple->src.u.udp.port;
		tm_flow->dst_port = tuple->dst.u.udp.port;
		break;
	default:
		break;
	}

	tm_flow->org_bytes = atomic64_read(&ct_acct->counter[IP_CT_DIR_ORIGINAL].bytes);
	tm_flow->org_pkts = atomic64_read(&ct_acct->counter[IP_CT_DIR_ORIGINAL].packets);
	tm_flow->ret_bytes = atomic64_read(&ct_acct->counter[IP_CT_DIR_REPLY].bytes);
	tm_flow->ret_pkts = atomic64_read(&ct_acct->counter[IP_CT_DIR_REPLY].packets);
	tm_flow->proto = l4proto->l4proto;
	tm_flow->flags = 0;
	fls_flow_print_tm_flow(tm_flow);

	return 1;
}

/*
 * Maximum conntrack entries collected per bucket per lock hold before
 * processing them outside the lock.  Limits the time spent holding a
 * bucket lock per pass.  Stack cost: 32 * 8 = 256 bytes.
 */
#define FLS_FLOW_BATCH_SIZE	32

/*
 * fls_flow_push_stats_req_work
 *	Worker Function to Push Stats to Userspace Periodically
 */
static void fls_flow_push_stats_req_work(struct work_struct *work)
{
	int i, batch_count, j;
	bool past_cursor;
	struct nf_conn *ct;
	struct nf_conntrack_tuple_hash *batch[FLS_FLOW_BATCH_SIZE];
	struct nf_conn_acct *ct_acct;
	struct nf_conntrack_tuple_hash *h, *cursor;
	struct hlist_nulls_node *n;
	struct nf_conntrack_tuple *tuple;
	const struct nf_conntrack_l4proto *l4proto;
	struct fls_flow_tm tm_flow;
	struct fls_flow_udp_clf udp_clf_flow;
	spinlock_t *lockp;

	FLS_TRACE("FLS_FLOW Workqueue Called\n");

	if (atomic_read(&fls_flow_work_active) == 0) {
		FLS_WARN("FLS Flow work is inactive.\n");
		return;
	}

	/*
	 * Iterate through nf_conntrack entries.  For each bucket, collect a
	 * bounded batch of referenced entries while holding the bucket lock,
	 * then process them all outside the lock.  If a bucket has more
	 * eligible entries than FLS_FLOW_BATCH_SIZE, resume after a cursor
	 * (the last collected entry's original-direction tuplehash pointer)
	 * on the next lock acquisition.
	 *
	 * The cursor is a struct nf_conntrack_tuple_hash * rather than an
	 * nf_conn * to avoid a false match on a same-bucket reply-direction
	 * entry that resolves to the same ct via nf_ct_tuplehash_to_ctrack.
	 * Holding nf_ct_get() on the cursor ct keeps the memory valid across
	 * the unlock.  If the cursor entry is removed or moves to another
	 * bucket during a resize, the scan exhausts the bucket without finding
	 * it, batch_count stays zero, and the walk advances cleanly.
	 *
	 * nf_conntrack_lock() participates in the nf_conntrack_locks_all
	 * serialisation protocol, so it blocks during any in-progress resize.
	 * After each lock acquisition, nf_conntrack_htable_size is rechecked
	 * under the lock: if a resize shrank the table below i since the last
	 * unlock, the walk is aborted cleanly.  Entries that moved to new
	 * buckets during a grow resize may be missed on this pass, which is
	 * acceptable for periodic stats.
	 */
	i = 0;
	cursor = NULL;

	while (true) {
		past_cursor = (cursor == NULL);
		batch_count = 0;
		lockp = &nf_conntrack_locks[i % CONNTRACK_LOCKS];

		/*
		 * Use nf_conntrack_lock() so this walker participates in
		 * the nf_conntrack_locks_all serialisation protocol
		 * used by hash-resize and nf_ct_iterate_cleanup().
		 */
		local_bh_disable();
		nf_conntrack_lock(lockp);

		/*
		 * A resize that shrank the table may have completed between
		 * the previous unlock and this re-lock.  nf_conntrack_lock()
		 * participates in the nf_conntrack_locks_all protocol, so any
		 * resize that finished before we acquired the lock is fully
		 * visible here.  Abort if i is now beyond the table boundary.
		 */
		if (i >= READ_ONCE(nf_conntrack_htable_size)) {
			spin_unlock(lockp);
			local_bh_enable();
			if (cursor) {
				nf_ct_put(nf_ct_tuplehash_to_ctrack(cursor));
				cursor = NULL;
			}
			break;
		}

		hlist_nulls_for_each_entry(h, n, &nf_conntrack_hash[i], hnnode) {
			ct = nf_ct_tuplehash_to_ctrack(h);
			if (unlikely(!ct)) {
				FLS_WARN("Unable to get nf_conn\n");
				continue;
			}

			if (!past_cursor) {
				if (h == cursor)
					past_cursor = true;
				continue;
			}

			if (nf_ct_should_gc(ct)) {
				continue;
			}

			if (nf_ct_is_dying(ct)) {
				FLS_TRACE("Connection: %p is dying, skipping", ct);
				continue;
			}

			if (NF_CT_DIRECTION(h)) {
				continue;
			}

			tuple = &ct->tuplehash[IP_CT_DIR_ORIGINAL].tuple;
			l4proto = nf_ct_l4proto_find(nf_ct_protonum(ct));

			if (tuple->src.l3num != NFPROTO_IPV4 && tuple->src.l3num != NFPROTO_IPV6) {
				FLS_TRACE("Connection: %p has invalid IP address", ct);
				continue;
			}

			if (!udp_clf_enabled) {
				if (l4proto->l4proto != IPPROTO_TCP && l4proto->l4proto != IPPROTO_UDP) {
					FLS_TRACE("Connection: %p isn't TCP or UDP", ct);
					continue;
				}
			} else {
				if (l4proto->l4proto != IPPROTO_UDP) {
					FLS_TRACE("Connection: %p isn't UDP", ct);
					continue;
				}
			}

			if (unlikely(!nf_conn_acct_find(ct))) {
				FLS_WARN("Unable to get stats for connection:%p \n", ct);
				continue;
			}

			if (!refcount_inc_not_zero(&ct->ct_general.use)) {
				FLS_WARN("Failed to get reference for connection: %p", ct);
				continue;
			}

			batch[batch_count++] = h;
			if (batch_count == FLS_FLOW_BATCH_SIZE) {
				break;
			}
		}

		spin_unlock(lockp);
		local_bh_enable();

		/*
		 * Advance the cursor before processing the batch so the extra
		 * reference is taken while all batch refs are still held.
		 * The old cursor ref is no longer needed once we have moved past it.
		 */
		{
			struct nf_conntrack_tuple_hash *old_cursor = cursor;

			if (batch_count == FLS_FLOW_BATCH_SIZE) {
				cursor = batch[batch_count - 1];
				ct = nf_ct_tuplehash_to_ctrack(cursor);
				/*
				 * Already hold ref while put in the batch.
				 */
				refcount_inc(&ct->ct_general.use);
			} else {
				cursor = NULL;
				i++;
			}

			if (old_cursor)
				nf_ct_put(nf_ct_tuplehash_to_ctrack(old_cursor));
		}

		/*
		 * Process the collected batch outside the bucket lock.
		 * fls_flow_fill_tm_flow() can reach fls_flow_get_macaddr_ipv4()/
		 * _ipv6() which acquires write_lock_bh(&tbl->lock) on the ARP/ND
		 * neighbour table -- a lock the conntrack subsystem never takes
		 * while holding a bucket lock.  All fields derived from 'ct'
		 * (tuple, l4proto, ct_acct) remain stable for as long as the
		 * reference is held.
		 */
		for (j = 0; j < batch_count; j++) {
			ct = nf_ct_tuplehash_to_ctrack(batch[j]);

			if (nf_ct_is_dying(ct)) {
				nf_ct_put(ct);
				continue;
			}

			tuple = &ct->tuplehash[IP_CT_DIR_ORIGINAL].tuple;
			l4proto = nf_ct_l4proto_find(nf_ct_protonum(ct));
			ct_acct = nf_conn_acct_find(ct);

			if (!udp_clf_enabled) {
				if (!fls_flow_fill_tm_flow(ct, tuple, l4proto, ct_acct, &tm_flow)) {
					FLS_WARN("Unable to get connection info:%p \n", ct);
					nf_ct_put(ct);
					continue;
				}

				if (!fls_chardev_enqueue(&tm_flow)) {
					FLS_INFO("FTM_MSG Dropped");
				}
			} else {
				if (!fls_flow_fill_udp_clf_flow(ct, tuple, l4proto, ct_acct, &udp_clf_flow)) {
					FLS_WARN("Unable to get connection info:%p \n", ct);
					nf_ct_put(ct);
					continue;
				}

				if (!fls_chardev_enqueue(&udp_clf_flow)) {
					FLS_INFO("FLS UDP_CLF MSG Dropped");
				}
			}

			nf_ct_put(ct);
		}

	}

	/*
	 * Breakpoint between seconds
	 */
	if (!udp_clf_enabled) {
		memset(&tm_flow, 0, sizeof(tm_flow));
		tm_flow.flags |= FLS_FLOW_FLAG_BREAK;
		if (!fls_chardev_enqueue(&tm_flow)) {
			FLS_INFO("FTM_MSG Dropped");
		}
	} else {
		memset(&udp_clf_flow, 0, sizeof(udp_clf_flow));
		udp_clf_flow.flags |= FLS_FLOW_FLAG_BREAK;
		if (!fls_chardev_enqueue(&udp_clf_flow)) {
			FLS_INFO("FLS UDP_CLF MSG Dropped");
		}
	}

	if (atomic_read(&fls_flow_work_active) == 1) {
		queue_delayed_work(fls_flow_workqueue, &fls_flow_work, FLS_FLOW_STATS_PUSH_PERIOD);
	} else {
		FLS_WARN("FLS flow work inactive. Push stats work not enqueued.\n");
	}
}

/*
 * fls_flow_init();
 */
bool fls_flow_init(void)
{
	if (fls_chardev_init()) {
		return false;
	}
	/*
	 * Create Workqueues
	 */
	fls_flow_workqueue = create_singlethread_workqueue("fls_flow_workqueue");
	if(!fls_flow_workqueue) {
		fls_chardev_shutdown();
		FLS_WARN("Failed to initialize FLS CMN workqueue\n");
		return false;
	}
	INIT_DELAYED_WORK(&fls_flow_work, fls_flow_push_stats_req_work);
	atomic_set(&fls_flow_work_active, 1);
	queue_delayed_work(fls_flow_workqueue, &fls_flow_work, FLS_FLOW_STATS_PUSH_PERIOD);
	FLS_TRACE("FLS CMN Init Success\n");

	return true;
}

/*
 * fls_flow_deinit()
 */
void fls_flow_deinit(void)
{
	fls_chardev_shutdown();
	/*
	 * Cancel the push stats req work and destroy workqueues
	 */
	atomic_set(&fls_flow_work_active, 0);
	cancel_delayed_work_sync(&fls_flow_work);
	flush_workqueue(fls_flow_workqueue);
	destroy_workqueue(fls_flow_workqueue);
}
