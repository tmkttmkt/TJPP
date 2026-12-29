/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file share_base.h Game state of share trading which does not belong to a single company. */

#ifndef SHARE_BASE_H
#define SHARE_BASE_H

#include "share_type.h"
#include "money_type.h"

/** A holder offering some of its shares to one other company. */
struct ShareOffer {
	ShareOfferID id = 0;     ///< Identifier used to answer the offer.
	CompanyID seller{};      ///< Company offering its shares.
	CompanyID buyer{};       ///< Company which may accept.
	CompanyID target{};      ///< Company whose shares are offered.
	uint32_t shares = 0;     ///< Number of shares offered.
	Money price = 0;         ///< Price for all offered shares together.
	bool approved = false;   ///< The issuing company agreed to the transfer.
	Money max_payment = 0;   ///< Most the seller pays to the market, which is what it was when the offer was made.
};

/** A company offering a fixed price per share to everybody holding shares of a public company. */
struct ShareTender {
	ShareOfferID id = 0;       ///< Identifier used to answer the offer.
	CompanyID offerer{};       ///< Company buying shares.
	CompanyID target{};        ///< Company whose shares are bought, may be the offerer.
	Money price = 0;           ///< Price per share.
	bool go_private = false;   ///< Buy the remaining shares and end public trading once two thirds are reached.
	uint8_t months_left = 0;   ///< Months before the offer ends.
	uint32_t market_float = 0; ///< Shares the market held when the offer was made.
};

/** What the offering company of a tender offer gets without anybody else acting. */
struct TenderSettlement {
	uint32_t market_shares = 0; ///< Shares bought from the market.
	bool squeeze_out = false;   ///< All remaining holders are bought out and the company goes private.
	Money cost = 0;             ///< What the offering company pays to the holders.
	Money market_payment = 0;   ///< What it pays to the market for its part of the money which leaves, on top of \a cost.
};

/** A company asking its shareholders to agree that it sends money to another company. */
struct ShareMoneyRequest {
	ShareOfferID id = 0;              ///< Identifier used to answer the request.
	CompanyID sender{};               ///< Company whose money is to be sent.
	CompanyID dest{};                 ///< Company which is to receive it.
	Money amount = 0;                 ///< The money.
	std::vector<CompanyID> approved; ///< Shareholders which agreed.
};

/** Two companies which may use each other's infrastructure, see infrastructure_func.h. */
struct InfraAgreement {
	CompanyID first{};  ///< The company with the lower number.
	CompanyID second{}; ///< The other company.
	uint8_t types = 0;  ///< Vehicle types as bits.
};

/** A company offering part of its property to another company, see asset_transfer.h. */
struct AssetOffer {
	ShareOfferID id = 0;              ///< Identifier used to answer the offer.
	CompanyID seller{};               ///< Company which gives the property.
	CompanyID buyer{};                ///< Company which may accept.
	Money price = 0;                  ///< Price for all of it.
	Money max_payment = 0;            ///< Most the seller pays to the market, which is what it was when the offer was made.
	uint64_t signature = 0;           ///< What was offered, so that the offer cannot be emptied afterwards.
	std::vector<uint8_t> selection;   ///< The selected property, as sent with the command.
	Money debt = 0;                   ///< Loan of the seller which the buyer takes over.
};

/**
 * What property a company got from another one. When the giver goes bankrupt the receiver takes over its debt, up to this, see
 * #PursueBankruptDebt.
 */
struct AssetReceipt {
	CompanyID giver{};    ///< Company the property came from.
	CompanyID receiver{}; ///< Company which got it.
	Money amount = 0;     ///< Worth of the property, less what was paid and the loan which came along.
	int32_t date = 0;     ///< Economy date of the transfer.
};

/** All share trading state which does not belong to a single company. */
struct ShareState {
	ShareOfferID next_id = 1;       ///< Identifier for the next offer.
	std::vector<ShareOffer> offers; ///< Open bilateral offers.
	std::vector<ShareTender> tenders; ///< Open tender offers.
	std::vector<ShareMoneyRequest> money_requests; ///< Money transfers waiting for the shareholders.
	std::vector<InfraAgreement> agreements; ///< Companies which use each other's infrastructure.
	std::vector<AssetOffer> asset_offers;   ///< Property offered to other companies.
	std::vector<AssetReceipt> asset_receipts; ///< Who got what from whom, for bankruptcies.
	Money market_cash = 0;          ///< Money of the investors of the stock market.
	bool market_seeded = false;     ///< Whether the market got its starting money.
	int32_t wave = 0;               ///< Mood of the whole stock market, in thousandths around 0.
};

extern ShareState _share_state;

#endif /* SHARE_BASE_H */
