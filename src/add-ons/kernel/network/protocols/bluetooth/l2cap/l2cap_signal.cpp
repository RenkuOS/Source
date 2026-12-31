/*
 * Copyright 2008 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */
#include <KernelExport.h>
#include <stdio.h>
#include <string.h>
#include <stdio.h>

#include <net/if_dl.h>
#include <net_datalink.h>
#include <NetBufferUtilities.h>

#include <l2cap.h>
#include "L2capEndpoint.h"
#include "L2capEndpointManager.h"
#include "l2cap_internal.h"
#include "l2cap_signal.h"
#include "l2cap_command.h"

#include <btDebug.h>

#include <bluetooth/L2CAP/btL2CAP.h>
#include <bluetooth/HCI/btHCI_command.h>


struct l2cap_config_options {
	uint16 mtu;
	bool mtu_set;
	uint16 flush_timeout;
	bool flush_timeout_set;
	l2cap_qos qos;
	bool qos_set;
	net_buffer* rejected;
};


// #pragma mark - incoming signals


static status_t
l2cap_handle_connection_req(HciConnection* conn, uint8 ident, net_buffer* buffer)
{
	NetBufferHeaderReader<l2cap_connection_req> command(buffer);
	if (command.Status() != B_OK)
		return ENOBUFS;

	const uint16 psm = le16toh(command->psm);
	const uint16 scid = le16toh(command->scid);

	L2capEndpoint* endpoint = gL2capEndpointManager.GetForPSM(psm);
	if (endpoint == NULL) {
		// Refuse connection.
		send_l2cap_connection_rsp(conn, ident, 0, scid,
			l2cap_connection_rsp::RESULT_PSM_NOT_SUPPORTED, 0);
		return B_OK;
	}

	endpoint->_HandleConnectionReq(conn, ident, psm, scid);
	gSocketModule->release_socket(endpoint->socket);
	return B_OK;
}


static void
l2cap_handle_connection_rsp(L2capEndpoint* endpoint, uint8 ident, net_buffer* buffer,
	bool& releaseIdent)
{
	NetBufferHeaderReader<l2cap_connection_rsp> command(buffer);
	if (command.Status() != B_OK)
		return;

	// A pending response is followed by the final one, with the same ident
	releaseIdent = le16toh(command->result) != l2cap_connection_rsp::RESULT_PENDING;

	if (endpoint == NULL) {
		ERROR("l2cap: connection response for an unknown ident %d\n", ident);
		return;
	}

	l2cap_connection_rsp response;
	response.dcid = le16toh(command->dcid);
	response.scid = le16toh(command->scid);
	response.result = le16toh(command->result);
	response.status = le16toh(command->status);

	TRACE("%s: dcid=%d scid=%d result=%d status%d\n",
		__func__, response.dcid, response.scid, response.result, response.status);

	endpoint->_HandleConnectionRsp(ident, response);
}


static void
parse_configuration_options(net_buffer* buffer, size_t offset, uint16 length,
	l2cap_config_options& options)
{
	while (offset < length) {
		l2cap_configuration_option option;
		if (offset + sizeof(option) > length
			|| gBufferModule->read(buffer, offset, &option, sizeof(option)) != B_OK)
			break;

		// the option must lie within this command
		if (offset + sizeof(option) + option.length > length)
			break;

		l2cap_configuration_option_value value;
		memset(&value, 0, sizeof(value));
		if (gBufferModule->read(buffer, offset + sizeof(option), &value,
				min_c(sizeof(value), option.length)) != B_OK) {
			break;
		}

		const bool hint = (option.type & l2cap_configuration_option::OPTION_HINT_BIT);
		option.type &= ~l2cap_configuration_option::OPTION_HINT_BIT;

		switch (option.type) {
			case l2cap_configuration_option::OPTION_MTU:
				// a short option would leave the value partly unread
				if (option.length < sizeof(value.mtu))
					break;
				options.mtu = le16toh(value.mtu);
				options.mtu_set = true;
				break;

			case l2cap_configuration_option::OPTION_FLUSH_TIMEOUT:
				if (option.length < sizeof(value.flush_timeout))
					break;
				options.flush_timeout = le16toh(value.flush_timeout);
				options.flush_timeout_set = true;
				break;

			case l2cap_configuration_option::OPTION_QOS:
				if (option.length < sizeof(value.qos))
					break;
				options.qos.flags = value.qos.flags;
				options.qos.service_type = value.qos.service_type;
				options.qos.token_rate = le32toh(value.qos.token_rate);
				options.qos.token_bucket_size = le32toh(value.qos.token_bucket_size);
				options.qos.peak_bandwidth = le32toh(value.qos.peak_bandwidth);
				options.qos.access_latency = le32toh(value.qos.access_latency);
				options.qos.delay_variation = le32toh(value.qos.delay_variation);
				options.qos_set = true;
				break;

			default: {
				if (hint)
					break;

				// Unknown option: we need to reject it.
				if (options.rejected == NULL)
					options.rejected = gBufferModule->create(128);
				if (options.rejected != NULL) {
					gBufferModule->append_cloned(options.rejected, buffer, offset,
						sizeof(option) + option.length);
				}
			}
		}

		offset += sizeof(option) + option.length;
	}
}


static status_t
l2cap_handle_configuration_req(HciConnection* conn, uint8 ident, net_buffer* buffer, uint16 length)
{
	NetBufferHeaderReader<l2cap_configuration_req> command(buffer);
	if (command.Status() != B_OK)
		return ENOBUFS;

	const uint16 dcid = le16toh(command->dcid);
	L2capEndpoint* endpoint = gL2capEndpointManager.GetForChannel(dcid);
	if (endpoint != NULL && !endpoint->IsOnConnection(conn)) {
		// channel IDs are global here: another link must not reach it
		gSocketModule->release_socket(endpoint->socket);
		endpoint = NULL;
	}
	if (endpoint == NULL) {
		ERROR("l2cap: unexpected configuration req: channel does not exist (cid=%d)\n", dcid);
		// the data are the rejected request's channel IDs, ours first; a
		// configuration request has only that one
		send_l2cap_command_reject(conn, ident,
			l2cap_command_reject::REJECTED_INVALID_CID, 0, dcid, 0);
		return B_ERROR;
	}

	const uint16 flags = le16toh(command->flags);

	// Read options (if any).
	l2cap_config_options options = {};
	parse_configuration_options(buffer, sizeof(l2cap_configuration_req), length, options);

	if (options.rejected != NULL) {
		// Reject without doing anything else.
		send_l2cap_configuration_rsp(conn, ident, endpoint->DestinationChannelID(), 0,
			l2cap_configuration_rsp::RESULT_UNKNOWN_OPTION, options.rejected);
		// the response got a clone of it
		gBufferModule->free(options.rejected);
		gSocketModule->release_socket(endpoint->socket);
		return B_OK;
	}

	endpoint->_HandleConfigurationReq(ident, flags,
		options.mtu_set ? &options.mtu : NULL,
		options.flush_timeout_set ? &options.flush_timeout : NULL,
		options.qos_set ? &options.qos : NULL);
	gSocketModule->release_socket(endpoint->socket);
	return B_OK;
}


static status_t
l2cap_handle_configuration_rsp(HciConnection* conn, L2capEndpoint* endpoint,
	uint8 ident, net_buffer* buffer, uint16 length, bool& releaseIdent)
{
	if (endpoint == NULL) {
		// The endpoint seems to be gone.
		return B_ERROR;
	}

	NetBufferHeaderReader<l2cap_configuration_rsp> command(buffer);
	if (command.Status() != B_OK)
		return ENOBUFS;

	const uint16 scid = le16toh(command->scid);
	const uint16 flags = le16toh(command->flags);
	const uint16 result = le16toh(command->result);
	// a pending response is followed by the final one, with the same ident
	releaseIdent = (flags & L2CAP_CFG_FLAG_CONTINUATION) == 0
		&& result != l2cap_configuration_rsp::RESULT_PENDING;

	// Read options (if any).
	l2cap_config_options options = {};
	parse_configuration_options(buffer, sizeof(l2cap_configuration_rsp), length, options);

	if (options.rejected != NULL) {
		// Reject without doing anything else.
		gBufferModule->free(options.rejected);
		send_l2cap_command_reject(conn, ident,
			l2cap_command_reject::REJECTED_NOT_UNDERSTOOD, 0, 0, 0);
		return B_OK;
	}

	// The ident's reference is released by our caller, after this. But an
	// answer that makes the endpoint give up its configuration while the
	// ident is still its own (a continued answer) releases it under the
	// endpoint's lock, and closing the channel then drops its binding: the
	// last two references of a child of a closed listener. Ours keeps the
	// endpoint until the lock is dropped, as for the requests.
	if (!gSocketModule->acquire_socket(endpoint->socket))
		return B_ERROR;
	endpoint->_HandleConfigurationRsp(ident, scid, flags, result,
		options.mtu_set ? &options.mtu : NULL,
		options.flush_timeout_set ? &options.flush_timeout : NULL,
		options.qos_set ? &options.qos : NULL);
	gSocketModule->release_socket(endpoint->socket);
	return B_OK;
}


static status_t
l2cap_handle_disconnection_req(HciConnection* conn, uint8 ident, net_buffer* buffer)
{
	NetBufferHeaderReader<l2cap_disconnection_req> command(buffer);
	if (command.Status() != B_OK)
		return ENOBUFS;

	const uint16 dcid = le16toh(command->dcid);
	L2capEndpoint* endpoint = gL2capEndpointManager.GetForChannel(dcid);
	if (endpoint != NULL && !endpoint->IsOnConnection(conn)) {
		// channel IDs are global here: another link must not reach it
		gSocketModule->release_socket(endpoint->socket);
		endpoint = NULL;
	}
	if (endpoint == NULL) {
		ERROR("l2cap: unexpected disconnection req: channel does not exist (cid=%d)\n", dcid);
		// the data are the rejected request's channel IDs, ours first
		send_l2cap_command_reject(conn, ident,
			l2cap_command_reject::REJECTED_INVALID_CID, 0, dcid,
			le16toh(command->scid));
		return B_ERROR;
	}

	const uint16 scid = le16toh(command->scid);

	endpoint->_HandleDisconnectionReq(ident, scid);
	gSocketModule->release_socket(endpoint->socket);
	return B_OK;
}


static status_t
l2cap_handle_disconnection_rsp(L2capEndpoint* endpoint, uint8 ident, net_buffer* buffer)
{
	NetBufferHeaderReader<l2cap_disconnection_rsp> command(buffer);
	if (command.Status() != B_OK)
		return ENOBUFS;

	const uint16 dcid = le16toh(command->dcid);
	const uint16 scid = le16toh(command->scid);

	if (endpoint == NULL) {
		ERROR("l2cap: disconnection response for an unknown ident %d\n", ident);
		return B_ERROR;
	}

	endpoint->_HandleDisconnectionRsp(ident, dcid, scid);
	return B_OK;
}


static status_t
l2cap_handle_echo_req(HciConnection *conn, uint8 ident, net_buffer* buffer, uint16 length)
{
	net_buffer* reply = gBufferModule->clone(buffer, false);
	if (reply == NULL)
		return ENOMEM;

	gBufferModule->trim(reply, length);
	return send_l2cap_command(conn, L2CAP_ECHO_RSP, ident, reply);
}


static status_t
l2cap_handle_echo_rsp(L2capEndpoint* endpoint, uint8 ident, net_buffer* buffer, uint16 length)
{
	// Not currently triggered by this module.
	return B_OK;
}


static status_t
l2cap_handle_info_req(HciConnection* conn, uint8 ident, net_buffer* buffer,
	uint16 length)
{
	// the buffer may hold more commands: the type has to be in this one
	if (length < sizeof(l2cap_information_req)) {
		return send_l2cap_command_reject(conn, ident,
			l2cap_command_reject::REJECTED_NOT_UNDERSTOOD, 0, 0, 0);
	}

	NetBufferHeaderReader<l2cap_information_req> command(buffer);
	if (command.Status() != B_OK)
		return ENOBUFS;

	const uint16 type = le16toh(command->type);

	net_buffer* reply = NULL;
	uint8 replyCode = 0;
	switch (type) {
		case l2cap_information_req::TYPE_CONNECTIONLESS_MTU:
		case l2cap_information_req::TYPE_EXTENDED_FEATURES:
		case l2cap_information_req::TYPE_FIXED_CHANNELS:
			reply = make_l2cap_information_rsp(replyCode, type,
				l2cap_information_rsp::RESULT_SUCCESS, L2CAP_MTU_DEFAULT);
			break;

	    default:
			ERROR("l2cap: unhandled information request type %d\n", type);
			reply = make_l2cap_information_rsp(replyCode, type,
				l2cap_information_rsp::RESULT_NOT_SUPPORTED, 0);
			break;
	}

	if (reply == NULL)
		return ENOMEM;

	return send_l2cap_command(conn, replyCode, ident, reply);
}


static status_t
l2cap_handle_info_rsp(L2capEndpoint* endpoint, uint8 ident, net_buffer* buffer)
{
	// Not currently triggered by this module.
	return B_OK;
}


static status_t
l2cap_handle_command_reject(L2capEndpoint* endpoint, uint8 ident, net_buffer* buffer)
{
	if (endpoint == NULL) {
		ERROR("l2cap: unexpected command rejected: ident %d unknown\n", ident);
		return B_ERROR;
	}

	NetBufferHeaderReader<l2cap_command_reject> command(buffer);
	if (command.Status() != B_OK)
		return ENOBUFS;

	const uint16 reason = le16toh(command->reason);
	TRACE("%s: reason=%d\n", __func__, command->reason);

	l2cap_command_reject_data data = {};
	gBufferModule->read(buffer, sizeof(l2cap_command_reject),
		&data, min_c(buffer->size, sizeof(l2cap_command_reject_data)));

	endpoint->_HandleCommandRejected(ident, reason, data);

	return B_OK;
}


// #pragma mark - outgoing signals



// with "trace true" in the bluetooth driver settings: every signaling command
static void
trace_signaling_command(const char* direction, uint8 code, uint8 ident,
	net_buffer* buffer, size_t offset)
{
	if (!gL2capTrace)
		return;

	uint8 data[16];
	size_t length = 0;
	if (buffer->size > offset) {
		length = min_c(sizeof(data), buffer->size - offset);
		if (gBufferModule->read(buffer, offset, data, length) != B_OK)
			length = 0;
	}

	char text[3 * sizeof(data) + 1];
	text[0] = '\0';
	for (size_t i = 0; i < length; i++)
		snprintf(text + 3 * i, 4, " %02x", data[i]);

	dprintf("l2cap: %s code %#x ident %u size %" B_PRIu32 ":%s\n", direction,
		code, ident, buffer->size - (uint32)offset, text);
}


status_t
send_l2cap_command(HciConnection* conn, uint8 code, uint8 ident, net_buffer* command,
	uint16 cid)
{
	// TODO: Command timeouts (probably in L2capEndpoint.)
	trace_signaling_command("out", code, ident, command, 0);
	{
		NetBufferPrepend<l2cap_command_header> header(command);
		header->code = code;
		header->ident = ident;
		header->length = htole16(command->size - sizeof(l2cap_command_header));
	} {
		NetBufferPrepend<l2cap_basic_header> basicHeader(command);
		basicHeader->length = htole16(command->size - sizeof(l2cap_basic_header));
		basicHeader->dcid = htole16(cid);
	}
	command->type = conn->handle;
	// PostACL() frees the command if it fails
	return btDevices->PostACL(conn->Hid, command);
}


status_t
send_l2cap_command_reject(HciConnection* conn, uint8 ident, uint16 reason,
	uint16 mtu, uint16 scid, uint16 dcid)
{
	uint8 code = 0;
	net_buffer* buffer = make_l2cap_command_reject(code, reason, mtu, scid, dcid);
	if (buffer == NULL)
		return ENOMEM;

	return send_l2cap_command(conn, code, ident, buffer);
}


status_t
send_l2cap_configuration_req(HciConnection* conn, uint8 ident, uint16 dcid, uint16 flags,
	uint16* mtu, uint16* flush_timeout, l2cap_qos* flow)
{
	uint8 code = 0;
	net_buffer* buffer = make_l2cap_configuration_req(code, dcid, flags, mtu, flush_timeout, flow);
	if (buffer == NULL)
		return ENOMEM;

	return send_l2cap_command(conn, code, ident, buffer);
}


status_t
send_l2cap_connection_req(HciConnection* conn, uint8 ident, uint16 psm, uint16 scid)
{
	uint8 code = 0;
	net_buffer* buffer = make_l2cap_connection_req(code, psm, scid);
	if (buffer == NULL)
		return ENOMEM;

	return send_l2cap_command(conn, code, ident, buffer);
}


status_t
send_l2cap_connection_rsp(HciConnection* conn, uint8 ident, uint16 dcid, uint16 scid,
	uint16 result, uint16 status)
{
	uint8 code = 0;
	net_buffer* buffer = make_l2cap_connection_rsp(code, dcid, scid, result, status);
	if (buffer == NULL)
		return ENOMEM;

	return send_l2cap_command(conn, code, ident, buffer);
}


status_t
send_l2cap_configuration_rsp(HciConnection* conn, uint8 ident, uint16 scid, uint16 flags,
	uint16 result, net_buffer* opt)
{
	uint8 code = 0;
	net_buffer* buffer = make_l2cap_configuration_rsp(code, scid, flags, result, opt);
	if (buffer == NULL)
		return ENOMEM;

	return send_l2cap_command(conn, code, ident, buffer);
}


status_t
send_l2cap_disconnection_req(HciConnection* conn, uint8 ident, uint16 dcid, uint16 scid)
{
	uint8 code = 0;
	net_buffer* buffer = make_l2cap_disconnection_req(code, dcid, scid);
	if (buffer == NULL)
		return ENOMEM;

	return send_l2cap_command(conn, code, ident, buffer);
}


status_t
send_l2cap_disconnection_rsp(HciConnection* conn, uint8 ident, uint16 dcid, uint16 scid)
{
	uint8 code = 0;
	net_buffer* buffer = make_l2cap_disconnection_rsp(code, dcid, scid);
	if (buffer == NULL)
		return ENOMEM;

	return send_l2cap_command(conn, code, ident, buffer);
}


// #pragma mark - dispatcher




status_t
l2cap_handle_signaling_command(HciConnection* connection, net_buffer* buffer)
{
	TRACE("%s: signal size=%" B_PRIu32 "\n", __func__, buffer->size);

	// TODO: If there are multiple commands in a packet, we could accumulate the
	// responses into a single packet also...

	while (buffer->size != 0) {
		NetBufferHeaderReader<l2cap_command_header> commandHeader(buffer);
		if (commandHeader.Status() != B_OK) {
			gBufferModule->free(buffer);
			return ENOBUFS;
		}

		const uint8 code = commandHeader->code;
		const uint8 ident = commandHeader->ident;
		const uint16 length = le16toh(commandHeader->length);
		trace_signaling_command("in ", code, ident, buffer,
			sizeof(l2cap_command_header));

		L2capEndpoint* endpoint = NULL;
		bool releaseIdent = false;
		if (L2CAP_IS_SIGNAL_RSP(code)) {
			endpoint = static_cast<L2capEndpoint*>(
				btCoreData->lookup_command_ident(connection, ident));
			releaseIdent = true;
		}

		if (buffer->size < length) {
			ERROR("%s: invalid L2CAP signaling command packet, code=%#x, "
				"ident=%d, length=%d, buffer size=%" B_PRIu32 "\n", __func__,
				code, ident, length, buffer->size);
			if (releaseIdent
				&& btCoreData->free_command_ident(connection, ident)
				&& endpoint != NULL)
				gSocketModule->release_socket(endpoint->socket);
			gBufferModule->free(buffer);
			return EMSGSIZE;
		}

		commandHeader.Remove();

		switch (code) {
			case L2CAP_COMMAND_REJECT_RSP:
				l2cap_handle_command_reject(endpoint, ident, buffer);
				break;

			case L2CAP_CONNECTION_REQ:
				l2cap_handle_connection_req(connection, ident, buffer);
				break;

			case L2CAP_CONNECTION_RSP:
				l2cap_handle_connection_rsp(endpoint, ident, buffer, releaseIdent);
				break;

			case L2CAP_CONFIGURATION_REQ:
				l2cap_handle_configuration_req(connection, ident,
					buffer, length);
				break;

			case L2CAP_CONFIGURATION_RSP:
				l2cap_handle_configuration_rsp(connection, endpoint, ident,
					buffer, length, releaseIdent);
				break;

			case L2CAP_DISCONNECTION_REQ:
				l2cap_handle_disconnection_req(connection, ident, buffer);
				break;

			case L2CAP_DISCONNECTION_RSP:
				l2cap_handle_disconnection_rsp(endpoint, ident, buffer);
				break;

			case L2CAP_ECHO_REQ:
				l2cap_handle_echo_req(connection, ident, buffer, length);
				break;

			case L2CAP_ECHO_RSP:
				l2cap_handle_echo_rsp(endpoint, ident, buffer, length);
				break;

			case L2CAP_INFORMATION_REQ:
				l2cap_handle_info_req(connection, ident, buffer, length);
				break;

			case L2CAP_INFORMATION_RSP:
				l2cap_handle_info_rsp(endpoint, ident, buffer);
				break;

			default:
				ERROR("l2cap: unknown L2CAP signaling command, "
					"code=%#x\n", code);
				send_l2cap_command_reject(connection, ident,
					l2cap_command_reject::REJECTED_NOT_UNDERSTOOD, 0, 0, 0);
				break;
		}

		// Only release the ident if no more signals with it are expected,
		// and the socket reference only if the ident was still ours: the
		// endpoint may have sent its request again from a timer, freeing it.
		if (releaseIdent
			&& btCoreData->free_command_ident(connection, ident)
			&& endpoint != NULL)
			gSocketModule->release_socket(endpoint->socket);

		// Advance to the next command (if any.)
		gBufferModule->remove_header(buffer, length);
	}

	gBufferModule->free(buffer);
	return B_OK;
}


static status_t
send_l2cap_le_conn_param_update_rsp(HciConnection* conn, uint8 ident, uint16 result)
{
	NetBufferDeleter<> buffer(gBufferModule->create(128));
	if (!buffer.IsSet())
		return ENOMEM;

	NetBufferPrepend<l2cap_le_conn_param_update_rsp> response(buffer.Get());
	if (response.Status() != B_OK)
		return ENOMEM;
	response->result = htole16(result);

	return send_l2cap_command(conn, L2CAP_LE_CONN_PARAM_UPDATE_RSP, ident,
		buffer.Detach(), L2CAP_LE_SIGNALING_CID);
}


/*!	The LE signaling channel (a fixed one, never a socket's.) Only the
	Connection Parameter Update Request is answered, with "accepted" and
	nothing more: the parameters the device asks for are no worse for us
	than any. Everything else is rejected as not understood.
*/
status_t
l2cap_le_handle_signaling(HciConnection* connection, net_buffer* buffer)
{
	TRACE("%s: signal size=%" B_PRIu32 "\n", __func__, buffer->size);

	while (buffer->size != 0) {
		NetBufferHeaderReader<l2cap_command_header> commandHeader(buffer);
		if (commandHeader.Status() != B_OK) {
			gBufferModule->free(buffer);
			return ENOBUFS;
		}

		const uint8 code = commandHeader->code;
		const uint8 ident = commandHeader->ident;
		const uint16 length = le16toh(commandHeader->length);
		trace_signaling_command("in ", code, ident, buffer,
			sizeof(l2cap_command_header));

		commandHeader.Remove();

		// only now, with the header removed, is buffer->size the payload
		if (buffer->size < length) {
			ERROR("%s: invalid LE signaling command packet, code=%#x, "
				"ident=%d, length=%d, buffer size=%" B_PRIu32 "\n", __func__,
				code, ident, length, buffer->size);
			gBufferModule->free(buffer);
			return EMSGSIZE;
		}

		if (ident == L2CAP_NULL_IDENT) {
			// malformed: no answer could ever be matched to it
			TRACE("l2cap: LE signaling command %#x with a null ident dropped\n",
				code);
			if (gBufferModule->remove_header(buffer, length) != B_OK)
				break;
			continue;
		}

		switch (code) {
			case L2CAP_LE_CONN_PARAM_UPDATE_REQ:
				if (length < sizeof(l2cap_le_conn_param_update_req)) {
					TRACE("l2cap: LE parameter update request too short "
						"(%d), dropped\n", length);
					break;
				}
				send_l2cap_le_conn_param_update_rsp(connection, ident,
					l2cap_le_conn_param_update_rsp::RESULT_ACCEPTED);
				break;

			default:
			{
				ERROR("l2cap: unknown LE signaling command, code=%#x\n", code);
				uint8 rejectCode = 0;
				net_buffer* reject = make_l2cap_command_reject(rejectCode,
					l2cap_command_reject::REJECTED_NOT_UNDERSTOOD, 0, 0, 0);
				if (reject != NULL) {
					send_l2cap_command(connection, rejectCode, ident, reject,
						L2CAP_LE_SIGNALING_CID);
				}
				break;
			}
		}

		// Advance to the next command (if any); what cannot be removed
		// must not be parsed as one either.
		if (gBufferModule->remove_header(buffer, length) != B_OK)
			break;
	}

	gBufferModule->free(buffer);
	return B_OK;
}
