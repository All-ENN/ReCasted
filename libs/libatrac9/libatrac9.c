#include "decinit.h"
#include "decoder.h"
#include "libatrac9.h"
#include "structures.h"
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#define ATRAC9_HANDLE_POOL_MAX 64
static void* s_handle_pool[ATRAC9_HANDLE_POOL_MAX];
static int s_handle_pool_count = 0;
static pthread_mutex_t s_pool_lock = PTHREAD_MUTEX_INITIALIZER;

void* Atrac9GetHandle()
{
	void* h = NULL;
	pthread_mutex_lock(&s_pool_lock);
	if (s_handle_pool_count > 0) {
		h = s_handle_pool[--s_handle_pool_count];
	}
	pthread_mutex_unlock(&s_pool_lock);
	if (h) {
		memset(h, 0, sizeof(Atrac9Handle));
		return h;
	}
	return calloc(1, sizeof(Atrac9Handle));
}

void Atrac9ReleaseHandle(void* handle)
{
	if (!handle) return;
	pthread_mutex_lock(&s_pool_lock);
	if (s_handle_pool_count < ATRAC9_HANDLE_POOL_MAX) {
		s_handle_pool[s_handle_pool_count++] = handle;
		pthread_mutex_unlock(&s_pool_lock);
		return;
	}
	pthread_mutex_unlock(&s_pool_lock);
	free(handle);
}

int Atrac9InitDecoder(void* handle, unsigned char * pConfigData)
{
	return InitDecoder(handle, pConfigData, 16);
}

int Atrac9Decode(void* handle, const unsigned char *pAtrac9Buffer, short *pPcmBuffer, int *pNBytesUsed)
{
	return Decode(handle, pAtrac9Buffer, (unsigned char*)pPcmBuffer, pNBytesUsed);
}

int Atrac9GetCodecInfo(void* handle, Atrac9CodecInfo * pCodecInfo)
{
	return GetCodecInfo(handle, (CodecInfo*)pCodecInfo);
}
