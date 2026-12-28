/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A Wintun adapter: created when opened, gone when closed, carrying bare IP
 * packets of up to 65535 bytes. wintun.dll is loaded at run time and only from
 * the executable's own directory. */
#ifndef WINTUN_DEV_H
#define WINTUN_DEV_H

#include <stdint.h>

struct wintun_dev;

/* Needs administrator rights. NULL on failure, after saying why on stderr. */
struct wintun_dev *wintun_dev_open(const wchar_t *name, uint64_t *luid);
void wintun_dev_close(struct wintun_dev *dev);
void *wintun_dev_event(const struct wintun_dev *dev); /* HANDLE */

/* The next packet Windows sent, or NULL if none is waiting. Give it back with
 * wintun_dev_release() before the next call. */
const uint8_t *wintun_dev_receive(struct wintun_dev *dev, int *len);
void wintun_dev_release(struct wintun_dev *dev, const uint8_t *packet);

/* Returns 0, or -1 if Windows has not kept up and the ring is full. */
int wintun_dev_send(struct wintun_dev *dev, const uint8_t *packet, int len);

#endif
