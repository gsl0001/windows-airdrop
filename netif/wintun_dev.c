/* SPDX-License-Identifier: GPL-3.0-or-later */
/* After winawdl's awdl/win/host_if.c (raph559/winawdl). */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <iphlpapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wintun_dev.h"

#define RING_BYTES 0x800000

/* Fixed, so Windows sees the same network, and keeps its firewall rules, on every run. */
static const GUID adapter_guid = {
	0x6f0c1b52, 0x3a8e, 0x4d17, {0x9c, 0x4b, 0x71, 0xe2, 0x05, 0xd8, 0xa6, 0x3f}};

/* The part of Wintun 0.14's wintun.h used here. */
struct wintun_dev {
	void *(WINAPI *CreateAdapter)(LPCWSTR name, LPCWSTR type, const GUID *guid);
	void(WINAPI *CloseAdapter)(void *adapter);
	void(WINAPI *GetAdapterLUID)(void *adapter, NET_LUID *luid);
	void *(WINAPI *StartSession)(void *adapter, DWORD capacity);
	void(WINAPI *EndSession)(void *session);
	HANDLE(WINAPI *GetReadWaitEvent)(void *session);
	BYTE *(WINAPI *ReceivePacket)(void *session, DWORD *size);
	void(WINAPI *ReleaseReceivePacket)(void *session, const BYTE *packet);
	BYTE *(WINAPI *AllocateSendPacket)(void *session, DWORD size);
	void(WINAPI *SendPacket)(void *session, const BYTE *packet);
	HMODULE dll;
	void *adapter, *session;
};

#define RESOLVE(dev, name) (((dev)->name = (void *) GetProcAddress((dev)->dll, "Wintun" #name)) != NULL)

static struct wintun_dev *fail(struct wintun_dev *dev, const char *what) {
	fprintf(stderr, "Wintun: %s (error %lu)\n", what, GetLastError());
	wintun_dev_close(dev);
	return NULL;
}

struct wintun_dev *wintun_dev_open(const wchar_t *name, uint64_t *luid) {
	struct wintun_dev *dev = calloc(1, sizeof(*dev));
	if (!dev)
		return NULL;
	/* awdl_link runs elevated, so a wintun.dll found anywhere else would too. */
	dev->dll = LoadLibraryExW(L"wintun.dll", NULL, LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
	if (!dev->dll)
		return fail(dev, "no usable wintun.dll beside awdl_link.exe");
	if (!RESOLVE(dev, CreateAdapter) || !RESOLVE(dev, CloseAdapter) || !RESOLVE(dev, GetAdapterLUID) ||
	    !RESOLVE(dev, StartSession) || !RESOLVE(dev, EndSession) || !RESOLVE(dev, GetReadWaitEvent) ||
	    !RESOLVE(dev, ReceivePacket) || !RESOLVE(dev, ReleaseReceivePacket) ||
	    !RESOLVE(dev, AllocateSendPacket) || !RESOLVE(dev, SendPacket))
		return fail(dev, "wintun.dll is not version 0.14");
	/* Windows may still be removing the previous session's adapter. */
	for (int tries = 0; tries < 40; tries++) {
		dev->adapter = dev->CreateAdapter(name, L"PulseIt", &adapter_guid);
		if (dev->adapter || GetLastError() != ERROR_ALREADY_EXISTS)
			break;
		Sleep(250);
	}
	if (!dev->adapter)
		return fail(dev, "cannot create the adapter; administrator rights are needed");
	dev->session = dev->StartSession(dev->adapter, RING_BYTES);
	if (!dev->session)
		return fail(dev, "cannot start the adapter");
	NET_LUID id;
	dev->GetAdapterLUID(dev->adapter, &id);
	*luid = id.Value;
	return dev;
}

void wintun_dev_close(struct wintun_dev *dev) {
	if (!dev)
		return;
	if (dev->session)
		dev->EndSession(dev->session);
	if (dev->adapter)
		dev->CloseAdapter(dev->adapter);
	if (dev->dll)
		FreeLibrary(dev->dll);
	free(dev);
}

void *wintun_dev_event(const struct wintun_dev *dev) {
	return dev->GetReadWaitEvent(dev->session);
}

const uint8_t *wintun_dev_receive(struct wintun_dev *dev, int *len) {
	DWORD size = 0;
	const uint8_t *packet = dev->ReceivePacket(dev->session, &size);
	*len = (int) size;
	return packet;
}

void wintun_dev_release(struct wintun_dev *dev, const uint8_t *packet) {
	dev->ReleaseReceivePacket(dev->session, packet);
}

int wintun_dev_send(struct wintun_dev *dev, const uint8_t *packet, int len) {
	BYTE *slot = dev->AllocateSendPacket(dev->session, (DWORD) len);
	if (!slot)
		return -1;
	memcpy(slot, packet, (size_t) len);
	dev->SendPacket(dev->session, slot);
	return 0;
}
