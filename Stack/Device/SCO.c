
/*
**          -+- Bluetooth -+-
** Copyright (c) 2026 by Rene W. Olsen
**
** SPDX-License-Identifier: GPL-3.0-or-later
*/

// --

#include "bt2_device.h"
#include "bt2_l2cap.h"
#include <interfaces/bluetooth2sco.h>

// --

#define HCI_READ_BUFFER_SIZE 0x1005U
#define HCI_SETUP_SYNCHRONOUS 0x0428U
#define HCI_SYNCHRONOUS_COMPLETE 0x2cU

// --

static void
PutValue( uint8_t *bytes, U32 value, U32 length )
{
	U32 index;

	for ( index = 0; index < length; index++ )
	{
		bytes[index] = value;
		value >>= 8;
	}
}

// --

static enum BTHCIResult
SetupSynchronous( const struct BTHCITransport *hci, const struct BTSCOSession *session,
	U16 acl, struct BTSCOLink *link, struct BTHCIError *error )
{
	enum BTHCIResult result;

	uint8_t command[20];
	uint8_t event[HCI_EVENT_MAX];
	U32 length;
	U32 reads;
	U32 idle;
	U32 byte;

	command[0] = HCI_SETUP_SYNCHRONOUS & 255;
	command[1] = HCI_SETUP_SYNCHRONOUS >> 8;
	command[2] = 17;

	PutValue( command + 3, acl, 2 );

	PutValue( command + 5, session->TxBandwidth, 4 );

	PutValue( command + 9, session->RxBandwidth, 4 );

	PutValue( command + 13, session->MaxLatency, 2 );

	PutValue( command + 15, session->VoiceSetting, 2 );

	command[17] = session->RetransmissionEffort;

	PutValue( command + 18, session->PacketTypes, 2 );

	error->Opcode = HCI_SETUP_SYNCHRONOUS;
	error->Status = 0;

	error->TransportError = hci->StartCommand( hci->Context, command, sizeof( command ) );

	if ( error->TransportError )
	{
		return ( BT_HCI_WRITE_ERROR );
	}

	reads = 64;
	idle = 0;

	while ( reads )
	{
		result = BT2_ReadEvent( hci, event, &length, &reads, error );

		if ( result != BT_HCI_OK )
		{
			if ( ( error->TransportError == BT_HCI_TRANSPORT_TIMEOUT ) && ( ++idle < 4 ) )
			{
				continue;
			}

			return ( result );
		}

		if ( ( event[0] == HCI_EVENT_COMMAND_STATUS ) && ( length == 6 ) &&
			( BT_ReadLE16( event + 4 ) == HCI_SETUP_SYNCHRONOUS ) && ( event[2] ) )
		{
			error->Status = event[2];

			return ( BT_HCI_COMMAND_ERROR );
		}

		if ( ( event[0] == 0x05 ) && ( length == 6 ) && ( ! event[2] ) &&
			( BT_ReadLE16( event + 3 ) == acl ) )
		{
			error->Status = event[5];

			return ( BT_HCI_COMMAND_ERROR );
		}

		if ( ( event[0] != HCI_SYNCHRONOUS_COMPLETE ) || ( length != 19 ) )
		{
			continue;
		}

		for ( byte = 0; byte < sizeof( session->Address ); byte++ )
		{
			if ( event[10 - byte] != session->Address[byte] )
			{
				break;
			}
		}

		if ( byte != sizeof( session->Address ) )
		{
			continue;
		}

		error->Status = event[2];

		if ( error->Status )
		{
			return ( BT_HCI_COMMAND_ERROR );
		}

		link->Handle = BT_ReadLE16( event + 3 );
		link->LinkType = event[11];
		link->RxPacketLength = BT_ReadLE16( event + 14 );
		link->TxPacketLength = BT_ReadLE16( event + 16 );
		link->AirMode = event[18];

		return ( ( link->Handle <= 0x0eff ) && ( ( link->LinkType == 0 ) || ( link->LinkType == 2 ) ) ?
			BT_HCI_OK : BT_HCI_INVALID_REPLY );
	}

	return ( BT_HCI_INVALID_REPLY );
}

// --

static S32
ValidSession( const struct BTSCOSession *session )
{
	return ( ( session ) && ( session->Exchange ) && ( session->MinimumBytesPerInterval ) &&
		( session->MinimumBytesPerInterval <= 1024 ) && ( session->PacketTypes ) );
}

// --

S32
BT2_SCOAddController( struct Bluetooth2SCOIFace *self, struct MsgPort *port,
	const struct BTControllerLocation *location )
{
	return ( RegisterController( (PTR) self->Data.LibBase, port, location,
		LECapabilities( TRUE ) | BT2_CAP_A2DP | BT2_CAP_PCM | BT2_CAP_HID | BT2_CAP_HID_INPUT |
		BT2_CAP_SHARE | BT2_CAP_PCM_ROUTE | BT2_CAP_SCO ) );
}

// --

enum BTHCIResult
BT2_SCOConnect( struct Bluetooth2SCOIFace *self, U32 unit, struct BTSCOSession *session, struct BTHCIError *error )
{
	static const struct BTControllerProbe empty;
	struct BTControllerProbe probe;
	struct BTControllerLocation location;
	struct Bluetooth2Base *base;

	if ( ( ! error ) || ( ! ValidSession( session ) ) )
	{
		return ( BT_HCI_INVALID_ARGUMENT );
	}

	base = (PTR) self->Data.LibBase;

	base->Exec->CopyMem( &empty, &probe, sizeof( probe ) );

	error->Opcode = 0;
	error->Status = 0;
	error->TransportError = 0;
	probe.Error = error;
	probe.SCO = session;

	return ( BT2_RequestSCO( base, unit, &location, &probe ) );
}

// --

enum BTHCIResult
BT2_SCORun( struct Bluetooth2SCOIFace *self, const struct BTSCOWire *wire,
	struct BTSCOSession *session, struct BTHCIError *error )
{
	struct Bluetooth2Base *base;
	struct BTPairRequest peer;
	struct BTPairKeys keys;
	struct BTSCOLink link;
	struct BTHCIError cleanup;
	enum BTHCIResult result;
	enum BTHCIResult closed;

	uint8_t key[BT_LINK_KEY_SIZE];
	uint8_t buffers[8];
	U16 acl;
	U32 byte;

	if ( ( ! error ) || ( ! ValidSession( session ) ) || ( ! wire ) || ( ! wire->Transfer ) ||
		( ! wire->HCI.StartCommand ) || ( ! wire->HCI.ReadEventChunk ) ||
		( wire->InStride < session->MinimumBytesPerInterval ) || ( wire->OutStride < session->MinimumBytesPerInterval ) )
	{
		return ( BT_HCI_INVALID_ARGUMENT );
	}

	result = BT_HCICommand( &wire->HCI, HCI_READ_BUFFER_SIZE, buffers, sizeof( buffers ), error );

	if ( result != BT_HCI_OK )
	{
		return ( result );
	}

	link.TxPayloadMax = buffers[3];

	link.TxBuffers = BT_ReadLE16( buffers + 6 );

	if ( ( ! link.TxPayloadMax ) || ( ! link.TxBuffers ) )
	{
		return ( BT_HCI_UNSUPPORTED );
	}

	base = (PTR) self->Data.LibBase;
	acl = BT_CLASSIC_INVALID_HANDLE;
	peer.PINLength = 0;
	keys = (struct BTPairKeys) { 0 };

	base->Exec->CopyMem( session->Address, peer.Address, sizeof( peer.Address ) );

	result = BT2_LoadBondKey( base, &wire->HCI, peer.Address, key, error );

	if ( result == BT_HCI_OK )
	{
		keys.Saved = key;

		result = BT2_OpenClassicLink( &wire->HCI, &peer, &keys, BT_ACL_PACKETS_AUDIO, &acl, error );

		if ( result == BT_HCI_OK )
		{
			result = BT2_AuthenticateClassicLink( &wire->HCI, &peer, &keys, acl, error );
		}

		if ( result == BT_HCI_OK )
		{
			result = SetupSynchronous( &wire->HCI, session, acl, &link, error );
		}

		if ( result == BT_HCI_OK )
		{
			result = session->Exchange( session->Context, &link, wire, error );
		}

		closed = BT2_CloseClassicLink( &wire->HCI, &peer, NULL, acl, &cleanup );

		if ( ( result == BT_HCI_OK ) && ( closed != BT_HCI_OK ) )
		{
			*error = cleanup;
			result = closed;
		}
	}

	for ( byte = 0; byte < sizeof( key ); byte++ )
	{
		( (volatile uint8_t *) key )[byte] = 0;
	}

	for ( byte = 0; byte < sizeof( keys.New ); byte++ )
	{
		( (volatile uint8_t *) keys.New )[byte] = 0;
	}

	return ( result );
}

// --
