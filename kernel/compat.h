/* SPDX-License-Identifier: Dual MIT/GPL */
#ifndef _TGW_RING_COMPAT_H
#define _TGW_RING_COMPAT_H

#include <linux/device.h>
#include <linux/timer.h>
#include <linux/version.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
#define tgw_class_create(name) class_create(name)
#else
#define tgw_class_create(name) class_create(THIS_MODULE, name)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
#define TGW_DEVNODE_CONST const
#else
#define TGW_DEVNODE_CONST
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
#define tgw_timer_delete_sync(t) timer_delete_sync(t)
#else
#define tgw_timer_delete_sync(t) del_timer_sync(t)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
#define tgw_timer_container_of(var, t, member) timer_container_of(var, t, member)
#else
#define tgw_timer_container_of(var, t, member) from_timer(var, t, member)
#endif

#endif /* _TGW_RING_COMPAT_H */
