#include "XDRInPacket.h"

#include <malloc.h>
#include <string.h>

#include <ByteOrder.h>
#include <KernelExport.h>

#include <kernel.h>

#include "nfs.h"

extern void 
XDRInPacketInit(struct XDRInPacket *packet)
{
	packet->fBuffer=NULL;
	packet->fOffset=0;
	packet->fSize=0;
	packet->fError=false;
}

extern void 
XDRInPacketDestroy(struct XDRInPacket *packet)
{
	free (packet->fBuffer);
}

extern bool
XDRInPacketError(struct XDRInPacket *packet)
{
	return packet->fError;
}

extern int32 
XDRInPacketGetInt32(struct XDRInPacket *packet)
{
	int32 val;

	if (packet->fOffset + 4 > packet->fSize || packet->fError) {
		packet->fError = true;
		return -1;
	}

	val=B_BENDIAN_TO_HOST_INT32(*((int32 *)&packet->fBuffer[packet->fOffset]));
	
	packet->fOffset+=4;
	
	return val;
}


status_t
XDRInPacketGetFixed(struct XDRInPacket *packet, void *buffer, size_t len)
{
	size_t roundedLen = (len + 3) & ~3;

	if (packet->fError)
		return B_ERROR;

	if (roundedLen > packet->fSize || packet->fOffset > packet->fSize - roundedLen) {
		packet->fError = true;
		return B_ERROR;
	}

	if (!IS_USER_ADDRESS(buffer))
		memcpy(buffer, &packet->fBuffer[packet->fOffset], len);
	else if (user_memcpy(buffer, &packet->fBuffer[packet->fOffset], len) != B_OK)
		return B_BAD_ADDRESS;

	packet->fOffset += roundedLen;
	return B_OK;
}


status_t
XDRInPacketGetDynamic(struct XDRInPacket *packet, void *buffer, size_t maxLen,
	size_t *len)
{
	int32 serverLen = XDRInPacketGetInt32(packet);

	if (packet->fError)
		return B_ERROR;

	if (serverLen < 0 || (size_t)serverLen > maxLen) {
		packet->fError = true;
		return B_ERROR;
	}

	*len = (size_t)serverLen;
	return XDRInPacketGetFixed(packet, buffer, *len);
}


extern char *
XDRInPacketGetString(struct XDRInPacket *packet)
{
	int32 size=XDRInPacketGetInt32(packet);
	char *string;

	if (packet->fError || size < 0 || (size_t)size > packet->fSize) {
		packet->fError = true;
		return NULL;
	}

	string=(char *)malloc(size+1);
	if (string == NULL) {
		packet->fError = true;
		return NULL;
	}

	string[size]=0;
	if (XDRInPacketGetFixed(packet,string,size) != B_OK) {
		free(string);
		return NULL;
	}
	
	return string;
}

extern void 
XDRInPacketSetTo(struct XDRInPacket *packet, uint8 *buffer, size_t size, size_t offset)
{
	free (packet->fBuffer);
	packet->fBuffer=buffer;
	packet->fSize=size;
	packet->fOffset=offset;
	packet->fError=false;
}
