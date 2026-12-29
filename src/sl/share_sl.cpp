/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file share_sl.cpp Saving and loading of share trading state which does not belong to a single company. */

#include "../stdafx.h"
#include "../share_base.h"

#include "saveload.h"
#include "extended_ver_sl.h"

#include "../safeguards.h"

struct ShareOfferStructHandler final : public TypedSaveLoadStructHandler<ShareOfferStructHandler, ShareState> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad description[] = {
			NSL("id",       SLE_VAR(ShareOffer, id,       SLE_UINT32)),
			NSL("seller",   SLE_VAR(ShareOffer, seller,   SLE_UINT8)),
			NSL("buyer",    SLE_VAR(ShareOffer, buyer,    SLE_UINT8)),
			NSL("target",   SLE_VAR(ShareOffer, target,   SLE_UINT8)),
			NSL("shares",   SLE_CONDVAR_X(ShareOffer, shares, SLE_FILE_U16 | SLE_VAR_U32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SHARES, 1, 1))),
			NSL("shares",   SLE_CONDVAR_X(ShareOffer, shares, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SHARES, 2))),
			NSL("price",    SLE_VAR(ShareOffer, price,    SLE_INT64)),
			NSL("approved", SLE_VAR(ShareOffer, approved, SLE_BOOL)),
			NSL("max_payment", SLE_VAR(ShareOffer, max_payment, SLE_INT64)),
		};
		return description;
	}

	void Save(ShareState *state) const override
	{
		SlSetStructListLength(state->offers.size());
		for (ShareOffer &offer : state->offers) SlObjectSaveFiltered(&offer, this->GetLoadDescription());
	}

	void Load(ShareState *state) const override
	{
		state->offers.resize(SlGetStructListLength(UINT32_MAX));
		for (ShareOffer &offer : state->offers) SlObjectLoadFiltered(&offer, this->GetLoadDescription());
	}

	void LoadCheck(ShareState *state) const override { this->Load(state); }
};

struct ShareTenderStructHandler final : public TypedSaveLoadStructHandler<ShareTenderStructHandler, ShareState> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad description[] = {
			NSL("id",           SLE_VAR(ShareTender, id,           SLE_UINT32)),
			NSL("offerer",      SLE_VAR(ShareTender, offerer,      SLE_UINT8)),
			NSL("target",       SLE_VAR(ShareTender, target,       SLE_UINT8)),
			NSL("price",        SLE_VAR(ShareTender, price,        SLE_INT64)),
			NSL("go_private",   SLE_VAR(ShareTender, go_private,   SLE_BOOL)),
			NSL("months_left",  SLE_VAR(ShareTender, months_left,  SLE_UINT8)),
			NSL("market_float", SLE_CONDVAR_X(ShareTender, market_float, SLE_FILE_U16 | SLE_VAR_U32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SHARES, 1, 1))),
			NSL("market_float", SLE_CONDVAR_X(ShareTender, market_float, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SHARES, 2))),
		};
		return description;
	}

	void Save(ShareState *state) const override
	{
		SlSetStructListLength(state->tenders.size());
		for (ShareTender &tender : state->tenders) SlObjectSaveFiltered(&tender, this->GetLoadDescription());
	}

	void Load(ShareState *state) const override
	{
		state->tenders.resize(SlGetStructListLength(UINT32_MAX));
		for (ShareTender &tender : state->tenders) SlObjectLoadFiltered(&tender, this->GetLoadDescription());
	}

	void LoadCheck(ShareState *state) const override { this->Load(state); }
};

struct ShareMoneyRequestStructHandler final : public TypedSaveLoadStructHandler<ShareMoneyRequestStructHandler, ShareState> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad description[] = {
			NSL("id",       SLE_VAR(ShareMoneyRequest, id,     SLE_UINT32)),
			NSL("sender",   SLE_VAR(ShareMoneyRequest, sender, SLE_UINT8)),
			NSL("dest",     SLE_VAR(ShareMoneyRequest, dest,   SLE_UINT8)),
			NSL("amount",   SLE_VAR(ShareMoneyRequest, amount, SLE_INT64)),
			NSL("approved", SLE_VARVEC(ShareMoneyRequest, approved, SLE_UINT8)),
		};
		return description;
	}

	void Save(ShareState *state) const override
	{
		SlSetStructListLength(state->money_requests.size());
		for (ShareMoneyRequest &request : state->money_requests) SlObjectSaveFiltered(&request, this->GetLoadDescription());
	}

	void Load(ShareState *state) const override
	{
		state->money_requests.resize(SlGetStructListLength(UINT32_MAX));
		for (ShareMoneyRequest &request : state->money_requests) SlObjectLoadFiltered(&request, this->GetLoadDescription());
	}

	void LoadCheck(ShareState *state) const override { this->Load(state); }
};

struct InfraAgreementStructHandler final : public TypedSaveLoadStructHandler<InfraAgreementStructHandler, ShareState> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad description[] = {
			NSL("first",  SLE_VAR(InfraAgreement, first,  SLE_UINT8)),
			NSL("second", SLE_VAR(InfraAgreement, second, SLE_UINT8)),
			NSL("types",  SLE_VAR(InfraAgreement, types,  SLE_UINT8)),
		};
		return description;
	}

	void Save(ShareState *state) const override
	{
		SlSetStructListLength(state->agreements.size());
		for (InfraAgreement &agreement : state->agreements) SlObjectSaveFiltered(&agreement, this->GetLoadDescription());
	}

	void Load(ShareState *state) const override
	{
		state->agreements.resize(SlGetStructListLength(UINT32_MAX));
		for (InfraAgreement &agreement : state->agreements) SlObjectLoadFiltered(&agreement, this->GetLoadDescription());
	}

	void LoadCheck(ShareState *state) const override { this->Load(state); }
};

struct AssetOfferStructHandler final : public TypedSaveLoadStructHandler<AssetOfferStructHandler, ShareState> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad description[] = {
			NSL("id",          SLE_VAR(AssetOffer, id,          SLE_UINT32)),
			NSL("seller",      SLE_VAR(AssetOffer, seller,      SLE_UINT8)),
			NSL("buyer",       SLE_VAR(AssetOffer, buyer,       SLE_UINT8)),
			NSL("price",       SLE_VAR(AssetOffer, price,       SLE_INT64)),
			NSL("max_payment", SLE_VAR(AssetOffer, max_payment, SLE_INT64)),
			NSL("signature",   SLE_VAR(AssetOffer, signature,   SLE_UINT64)),
			NSL("selection",   SLE_VARVEC(AssetOffer, selection, SLE_UINT8)),
			NSL("debt",        SLE_VAR(AssetOffer, debt,        SLE_INT64)),
		};
		return description;
	}

	void Save(ShareState *state) const override
	{
		SlSetStructListLength(state->asset_offers.size());
		for (AssetOffer &offer : state->asset_offers) SlObjectSaveFiltered(&offer, this->GetLoadDescription());
	}

	void Load(ShareState *state) const override
	{
		state->asset_offers.resize(SlGetStructListLength(UINT32_MAX));
		for (AssetOffer &offer : state->asset_offers) SlObjectLoadFiltered(&offer, this->GetLoadDescription());
	}

	void LoadCheck(ShareState *state) const override { this->Load(state); }
};

struct AssetReceiptStructHandler final : public TypedSaveLoadStructHandler<AssetReceiptStructHandler, ShareState> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad description[] = {
			NSL("giver",    SLE_VAR(AssetReceipt, giver,    SLE_UINT8)),
			NSL("receiver", SLE_VAR(AssetReceipt, receiver, SLE_UINT8)),
			NSL("amount",   SLE_VAR(AssetReceipt, amount,   SLE_INT64)),
			NSL("date",     SLE_VAR(AssetReceipt, date,     SLE_INT32)),
		};
		return description;
	}

	void Save(ShareState *state) const override
	{
		SlSetStructListLength(state->asset_receipts.size());
		for (AssetReceipt &receipt : state->asset_receipts) SlObjectSaveFiltered(&receipt, this->GetLoadDescription());
	}

	void Load(ShareState *state) const override
	{
		state->asset_receipts.resize(SlGetStructListLength(UINT32_MAX));
		for (AssetReceipt &receipt : state->asset_receipts) SlObjectLoadFiltered(&receipt, this->GetLoadDescription());
	}

	void LoadCheck(ShareState *state) const override { this->Load(state); }
};

static const NamedSaveLoad _share_state_desc[] = {
	NSL("next_id", SLE_VAR(ShareState, next_id, SLE_UINT32)),
	NSLT_STRUCTLIST<ShareOfferStructHandler>("offers"),
	NSL("market_cash", SLE_VAR(ShareState, market_cash, SLE_INT64)),
	NSL("market_seeded", SLE_VAR(ShareState, market_seeded, SLE_BOOL)),
	NSL("wave", SLE_CONDVAR_X(ShareState, wave, SLE_INT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SHARES, 2))),
	NSLT_STRUCTLIST<ShareTenderStructHandler>("tenders"),
	NSLT_STRUCTLIST<ShareMoneyRequestStructHandler>("money_requests"),
	NSLT_STRUCTLIST<InfraAgreementStructHandler>("agreements"),
	NSLT_STRUCTLIST<AssetOfferStructHandler>("asset_offers"),
	NSLT_STRUCTLIST<AssetReceiptStructHandler>("asset_receipts"),
};

static void Save_TJSH()
{
	SaveLoadTableData slt = SlTableHeader(_share_state_desc);
	SlSaveTableObjectChunk(slt, &_share_state);
}

static void Load_TJSH()
{
	SaveLoadTableData slt = SlTableHeaderOrRiff(_share_state_desc);
	SlLoadTableOrRiffFiltered(slt, &_share_state);
}

static void Check_TJSH()
{
	SlSkipChunkContents();
}

/** JGRPP 0.74.0 does not know this chunk. */
static ChunkSaveLoadSpecialOpResult Special_TJSH(uint32_t, ChunkSaveLoadSpecialOp op)
{
	if (op == CSLSO_SHOULD_SAVE_CHUNK && _sl_export_jgrpp) return CSLSOR_DONT_SAVE_CHUNK;
	return CSLSOR_NONE;
}

static const ChunkHandler share_chunk_handlers[] = {
	{ 'TJSH', Save_TJSH, Load_TJSH, nullptr, Check_TJSH, ChunkType::Table, Special_TJSH },
};

extern const ChunkHandlerTable _share_chunk_handlers(share_chunk_handlers);
