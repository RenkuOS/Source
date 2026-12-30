/*
 * Copyright 2003-2004, Waldemar Kornewald <wkornew@gmx.net>
 * Distributed under the terms of the MIT License.
 */

#include <arpa/inet.h>
#include <ByteOrder.h>
#include <NetBufferUtilities.h>
#include <net_buffer.h>

#include "DiscoveryPacket.h"

DiscoveryPacket::DiscoveryPacket(uint8 code, uint16 sessionID)
	: fCode(code),
	fSessionID(sessionID),
	fInitStatus(B_OK)
{
}


DiscoveryPacket::DiscoveryPacket(net_buffer *packet, uint32 start)
{
	// decode packet
	NetBufferHeaderReader<pppoe_header> bufferheader(packet);
	if (bufferheader.Status() != B_OK) {
		dprintf("NetBufferHeaderReader create fail\n");
		fInitStatus = B_ERROR;
		return;
	}
	pppoe_header &header = bufferheader.Data();
	
	SetCode(header.code);
	
	uint16 length = ntohs(header.length);
	
	if(length > packet->size - PPPoE_HEADER_SIZE) {
		dprintf("packet size less than pppoe payload\n");
		dprintf("pppoe payload: %d\n", length);
		dprintf("PPPoE_HEADER_SIZE: %d\n", PPPoE_HEADER_SIZE);
		dprintf("packet->size: %" B_PRIu32 "\n", packet->size);
		fInitStatus = B_ERROR;
		return;
			// there are no tags (or one corrupted tag)
	}
	
	// The tags are read from a copy: the header reader only holds the header
	// itself when the buffer is not contiguous.
	uint8 *tags = (uint8*)malloc(length > 0 ? length : 1);
	if (tags == NULL) {
		fInitStatus = B_NO_MEMORY;
		return;
	}
	if (gBufferModule->read(packet, PPPoE_HEADER_SIZE, tags, length) != B_OK) {
		free(tags);
		fInitStatus = B_ERROR;
		return;
	}

	int32 position = 0;
	pppoe_tag *tag;
	
	while(position + 4 <= length) {
		tag = (pppoe_tag*) (tags + position);
		uint16 tagLength = ntohs(tag->length);

		// the tag must lie within the payload
		if (tagLength > length - position - 4) {
			dprintf("PPPoE: tag longer than the packet\n");
			break;
		}
		position += tagLength + 4;
		
		AddTag(ntohs(tag->type), tag->data, tagLength);
	}
	
	free(tags);
	fInitStatus = B_OK;
}


DiscoveryPacket::~DiscoveryPacket()
{
	for(int32 index = 0; index < CountTags(); index++)
		free(TagAt(index));
}


bool
DiscoveryPacket::AddTag(uint16 type, const void *data, uint16 length, int32 index)
{
	pppoe_tag *add = (pppoe_tag*) malloc(length + 4);
	if (add == NULL)
		return false;
	add->type = type;
	add->length = length;
	memcpy(add->data, data, length);
	
	bool status;
	if(index < 0)
		status = fTags.AddItem(add);
	else
		status = fTags.AddItem(add, index);
	if(!status) {
		free(add);
		return false;
	}
	
	return true;
}


bool
DiscoveryPacket::RemoveTag(pppoe_tag *tag)
{
	if(!fTags.HasItem(tag))
		return false;
	
	fTags.RemoveItem(tag);
	free(tag);
	
	return true;
}


pppoe_tag*
DiscoveryPacket::TagAt(int32 index) const
{
	pppoe_tag *tag = fTags.ItemAt(index);
	
	if(tag == fTags.GetDefaultItem())
		return NULL;
	
	return tag;
}


pppoe_tag*
DiscoveryPacket::TagWithType(uint16 type) const
{
	pppoe_tag *tag;
	
	for(int32 index = 0; index < CountTags(); index++) {
		tag = TagAt(index);
		if(tag && tag->type == type)
			return tag;
	}
	
	return NULL;
}


net_buffer*
DiscoveryPacket::ToNetBuffer(uint32 MTU)
{
	net_buffer *packet = gBufferModule->create(256);
	if (packet == NULL) {
		dprintf("create buffer failure\n");
		return NULL;
	}

	const size_t kPacketSize = 1492;
	pppoe_header *header ;
	status_t status = gBufferModule->append_size(packet, kPacketSize,
		(void **)&header);
	if (status != B_OK) {
		dprintf("append size failure\n");
		gBufferModule->free(packet);
		return NULL;
	}
	
	header->version = PPPoE_VERSION;
	header->type = PPPoE_TYPE;
	header->code = Code();
	header->sessionID = SessionID();
	
	// the tags go behind the header, in the packet as allocated above
	size_t space = kPacketSize - PPPoE_HEADER_SIZE;
	if (MTU < space)
		space = MTU;
	size_t length = 0;
	pppoe_tag *tag;
	
	for(int32 index = 0; index < CountTags(); index++) {
		tag = TagAt(index);
		
		// make sure we have enough space left, for the tag header as well
		// (length never exceeds space)
		if((size_t)tag->length + 4 > space - length) {
			gBufferModule->free(packet);
			return NULL;
		}
		
		*((uint16*)(header->data + length)) = htons(tag->type);
		length += 2;
		*((uint16*)(header->data + length)) = htons(tag->length);
		length += 2;
		memcpy(header->data + length, tag->data, tag->length);
		length += tag->length;
	}
	
	header->length = htons((uint16)length);
	status = gBufferModule->trim(packet, length + PPPoE_HEADER_SIZE);
	if (status != B_OK) {
		dprintf("trim buffer failure\n");
		gBufferModule->free(packet);
		return NULL;
	}

	return packet;
}
