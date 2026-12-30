/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file share_cmd.cpp Commands related to company shares. */

#include "stdafx.h"
#include "command_func.h"
#include "company_base.h"
#include "company_func.h"
#include "economy_func.h"
#include "network/network.h"
#include "network/network_admin.h"
#include "network/network_func.h"
#include "window_func.h"
#include "share_base.h"
#include "share_cmd.h"
#include "share_func.h"
#include "share_gui.h"

#include "table/strings.h"

#include "safeguards.h"

/** Get the company issuing the command, if share trading is possible at all. */
static Company *GetShareTrader()
{
	if (!_settings_game.economy.allow_shares) return nullptr;
	return Company::GetIfValid(_current_company);
}

/**
 * Offers between two companies name any price, so they would be a way around the setting which forbids giving money.
 * The same goes for companies accepting a tender offer.
 */
static bool CanTradeDirectly()
{
	return _settings_game.economy.give_money;
}

/**
 * Does this transfer still need the agreement of the issuing company?
 * @param offer The bilateral offer.
 * @return True when the offer cannot be accepted yet.
 */
bool ShareOfferNeedsApproval(const ShareOffer &offer)
{
	if (offer.target == offer.seller || offer.target == offer.buyer) return false;
	return !Company::Get(offer.target)->shares_public && !offer.approved;
}

/**
 * A company which may not give away money may not give away its property either, or it could found a subsidiary with
 * its money and hand that over. So it may only part with shares, its own ones too, for at least what they are worth to
 * the company which gets them. Selling to the stock market is at the market price and not restricted.
 * @param seller Company handing over the shares.
 * @param target Company whose shares are handed over.
 * @param shares Number of shares.
 * @param price What the seller gets for all of them.
 * @return True if the price is too low.
 */
static bool IsGivingAwayProperty(CompanyID seller, CompanyID target, uint32_t shares, Money price)
{
	if (CanPayOutShareFunds(seller)) return false;
	return price < GetShareHoldingValue(Company::Get(target), shares);
}

/** Whether a command values property and never changes any, see #SharePropertyScope. */
bool IsSharePropertyCommand(Commands cmd)
{
	switch (cmd) {
		case Commands::ShareOfferCreate:
		case Commands::ShareOfferRespond:
		case Commands::SharePublish:
		case Commands::ShareMarketTrade:
		case Commands::ShareTenderCreate:
		case Commands::ShareTenderRespond:
		case Commands::ShareIssue:
		case Commands::ShareAllot:
			return true;
		default:
			return false;
	}
}

/**
 * Offer some of your shares to another company.
 * @param flags operation to perform
 * @param buyer company which may accept the offer
 * @param target company whose shares are offered
 * @param shares number of shares
 * @param price price for all of the shares
 * @return the cost of this operation or an error
 */
CommandCost CmdShareOfferCreate(DoCommandFlags flags, CompanyID buyer, CompanyID target, uint32_t shares, Money price)
{
	const SharePropertyScope property;
	const Company *seller = GetShareTrader();
	const Company *t = Company::GetIfValid(target);
	if (seller == nullptr || t == nullptr || !Company::IsValidID(buyer) || buyer == seller->index) return CMD_ERROR;
	if (shares == 0 || shares > SHARES_MAX_ISSUED || price < 0) return CMD_ERROR;
	if (!CanTradeDirectly()) return CommandCost(STR_ERROR_SHARES_NO_DIRECT_TRADE);
	if (t->shares.Get(seller->index) < shares) return CommandCost(STR_ERROR_SHARES_NOT_ENOUGH);

	const auto open = std::ranges::count(_share_state.offers, seller->index, &ShareOffer::seller);
	if (open >= MAX_SHARE_OFFERS_PER_COMPANY) return CommandCost(STR_ERROR_SHARES_TOO_MANY_OFFERS);
	if (IsGivingAwayProperty(seller->index, target, shares, price)) return CommandCost(STR_ERROR_SHARES_TOO_CHEAP);

	/* The seller agrees to what it has to pay to the market now. The offer cannot be accepted once that has risen. */
	const std::optional<ShareTradePayments> market = GetShareTradePayments(t, buyer, seller->index, shares, price);
	if (!market.has_value()) return CommandCost(STR_ERROR_SHARES_MARKET_PART);

	if (flags.Test(DoCommandFlag::Execute)) {
		const ShareOfferID id = GetNextShareID();
		_share_state.next_id = id + 1;
		_share_state.offers.push_back({id, seller->index, buyer, target, shares, price, false, market->seller});
		AddShareOfferNews(_share_state.offers.back());
		InvalidateShareWindows();
	}
	return CommandCost();
}

/**
 * Accept, reject, withdraw or approve a share offer.
 * @param flags operation to perform
 * @param id the offer
 * @param action what to do with it
 * @param max_total most to pay when accepting, with the payment to the market
 * @return the cost of this operation or an error
 */
CommandCost CmdShareOfferRespond(DoCommandFlags flags, ShareOfferID id, ShareOfferAction action, Money max_total)
{
	const SharePropertyScope property;
	const Company *actor = GetShareTrader();
	if (actor == nullptr || action >= ShareOfferAction::End) return CMD_ERROR;

	auto it = std::ranges::find(_share_state.offers, id, &ShareOffer::id);
	if (it == _share_state.offers.end()) return CommandCost(STR_ERROR_SHARES_NO_OFFER);
	const ShareOffer offer = *it;

	const CompanyID me = actor->index;
	switch (action) {
		case ShareOfferAction::Cancel:
			if (me != offer.seller) return CommandCost(STR_ERROR_SHARES_NOT_YOUR_OFFER);
			if (flags.Test(DoCommandFlag::Execute)) {
				_share_state.offers.erase(it);
				InvalidateShareWindows();
			}
			return CommandCost();

		case ShareOfferAction::Reject:
			/* The issuing company only has a say while it is private, otherwise this would be a veto. */
			if (me != offer.buyer && (me != offer.target || Company::Get(offer.target)->shares_public)) return CommandCost(STR_ERROR_SHARES_NOT_YOUR_OFFER);
			if (flags.Test(DoCommandFlag::Execute)) {
				_share_state.offers.erase(it);
				InvalidateShareWindows();
			}
			return CommandCost();

		case ShareOfferAction::Approve:
			if (me != offer.target) return CommandCost(STR_ERROR_SHARES_NOT_YOUR_OFFER);
			if (flags.Test(DoCommandFlag::Execute)) {
				it->approved = true;
				InvalidateShareWindows();
			}
			return CommandCost();

		case ShareOfferAction::Accept: {
			if (me != offer.buyer) return CommandCost(STR_ERROR_SHARES_NOT_YOUR_OFFER);
			if (!CanTradeDirectly()) return CommandCost(STR_ERROR_SHARES_NO_DIRECT_TRADE);
			if (offer.price > 0 && !CanPayOutShareFunds(me)) return CommandCost(STR_ERROR_SHARES_SUBSIDIARY_MONEY);
			if (IsGivingAwayProperty(offer.seller, offer.target, offer.shares, offer.price)) return CommandCost(STR_ERROR_SHARES_TOO_CHEAP);
			Company *target = Company::Get(offer.target);
			if (ShareOfferNeedsApproval(offer)) return CommandCost(STR_ERROR_SHARES_NEED_APPROVAL);
			if (target->shares.Get(offer.seller) < offer.shares) return CommandCost(STR_ERROR_SHARES_NOT_ENOUGH);
			if (!CanReceiveShares(me, offer.seller, offer.target, offer.shares)) return CommandCost(STR_ERROR_SHARES_PARENT_CYCLE);

			/* A price away from the worth of the shares moves money, of which the market has to get its part. */
			const std::optional<ShareTradePayments> market = GetShareTradePayments(target, me, offer.seller, offer.shares, offer.price);
			if (!market.has_value()) return CommandCost(STR_ERROR_SHARES_MARKET_PART);
			if (market->seller > offer.max_payment) return CommandCost(STR_ERROR_SHARES_PAYMENT_ROSE);
			const Money cost = offer.price + market->buyer;
			if (cost > max_total) return CommandCost(STR_ERROR_SHARES_PRICE_LIMIT);
			if (cost > GetShareFunds(me)) return CommandCost(STR_ERROR_SHARES_OWN_FUNDS);
			if (market->seller > GetShareFunds(offer.seller) + offer.price) return CommandCost(STR_ERROR_SHARES_MARKET_PART);

			if (flags.Test(DoCommandFlag::Execute)) {
				_share_state.offers.erase(it);
				TransferShares(target, offer.seller, me, offer.shares);
				_share_state.market_cash += market->buyer + market->seller;
				/* The framework takes the price from the buyer, the seller is paid here. */
				SubtractMoneyFromCompany(offer.seller, CommandCost(ExpensesType::Other, market->seller - offer.price));
			}
			return CommandCost(ExpensesType::Other, cost);
		}

		default: NOT_REACHED();
	}
}

/**
 * Make your company public by selling some of its own shares to the stock market.
 * @param flags operation to perform
 * @param shares number of own shares to sell, may be 0 when the market holds shares already
 * @param min_total least acceptable money for them
 * @return the cost of this operation or an error
 */
CommandCost CmdSharePublish(DoCommandFlags flags, uint32_t shares, Money min_total)
{
	const SharePropertyScope property;
	Company *c = GetShareTrader();
	if (c == nullptr || shares > SHARES_MAX_ISSUED) return CMD_ERROR;
	/* A private company whose shares reached the market can start trading without selling more. */
	if (shares == 0 && c->shares.Get(SHARE_HOLDER_MARKET) == 0) return CMD_ERROR;
	if (c->shares_public) return CommandCost(STR_ERROR_SHARES_ALREADY_PUBLIC);
	if (c->age_years < _settings_game.economy.min_years_for_shares) return CommandCost(STR_ERROR_PROTECTED);
	if (c->shares.Get(c->index) < shares) return CommandCost(STR_ERROR_SHARES_NOT_ENOUGH);

	/* The dividend of a company going public starts at the usual rate, which the price of the sale counts with. */
	const uint32_t paid = SHARE_LISTING_DIVIDEND * SHARE_DIVIDEND_UNITS;
	if (shares > GetShareIntakeRoom(c, paid)) return CommandCost(STR_ERROR_SHARES_INTAKE_LIMIT);
	const Money proceeds = GetShareSaleProceeds(c, c->index, shares, paid);
	if (_share_state.market_cash < proceeds) return CommandCost(STR_ERROR_SHARES_MARKET_FUNDS);
	if (proceeds < min_total) return CommandCost(STR_ERROR_SHARES_PRICE_LIMIT);

	if (flags.Test(DoCommandFlag::Execute)) {
		c->shares_public = true;
		c->dividend_rate = SHARE_LISTING_DIVIDEND;
		c->dividend_paid = SHARE_LISTING_DIVIDEND * SHARE_DIVIDEND_UNITS;
		_share_state.market_cash -= proceeds;
		c->share_intake += shares;
		TransferShares(c, c->index, SHARE_HOLDER_MARKET, shares);
		RecordShareMarketTrade(c->index, -static_cast<int64_t>(shares));
		/* Going public without selling moves no shares. */
		InvalidateWindowData(WindowClass::Company, c->index);
		InvalidateShareWindows();
	}
	return CommandCost(ExpensesType::Other, -proceeds);
}

/**
 * Buy shares of a public company from the stock market, or sell them to it. The market can hold shares of a private
 * company, when their holder ceased to exist. Only the company itself can buy those back.
 * @param flags operation to perform
 * @param target company whose shares are traded
 * @param buy true to buy, false to sell
 * @param shares number of shares
 * @param limit most to pay when buying, least to receive when selling
 * @return the cost of this operation or an error
 */
CommandCost CmdShareMarketTrade(DoCommandFlags flags, CompanyID target, bool buy, uint32_t shares, Money limit)
{
	const SharePropertyScope property;
	const Company *actor = GetShareTrader();
	Company *t = Company::GetIfValid(target);
	if (actor == nullptr || t == nullptr || shares == 0 || shares > SHARES_MAX_ISSUED) return CMD_ERROR;
	const CompanyID me = actor->index;
	if (!t->shares_public && !(buy && me == target)) return CommandCost(STR_ERROR_SHARES_NOT_PUBLIC);

	const uint32_t market_shares = t->shares.Get(SHARE_HOLDER_MARKET);
	const uint32_t issued = t->shares.Issued();
	if (buy) {
		if (market_shares < shares) return CommandCost(STR_ERROR_SHARES_NOT_ENOUGH);
		if (!CanReceiveShares(me, SHARE_HOLDER_MARKET, target, shares)) return CommandCost(STR_ERROR_SHARES_PARENT_CYCLE);
		const std::optional<Money> total = GetShareBuyTotal(t, me, shares);
		if (!total.has_value()) return CommandCost(STR_ERROR_SHARES_MARKET_PART);
		const Money cost = *total;
		if (cost > limit) return CommandCost(STR_ERROR_SHARES_PRICE_LIMIT);
		if (cost > GetShareFunds(me)) return CommandCost(STR_ERROR_SHARES_OWN_FUNDS);

		if (flags.Test(DoCommandFlag::Execute)) {
			_share_state.market_cash += cost;
			TransferShares(t, SHARE_HOLDER_MARKET, me, shares);
			RecordShareMarketTrade(target, shares);
		}
		return CommandCost(ExpensesType::Other, cost);
	}

	if (t->shares.Get(me) < shares) return CommandCost(STR_ERROR_SHARES_NOT_ENOUGH);
	if (shares > GetShareIntakeRoom(t)) return CommandCost(STR_ERROR_SHARES_INTAKE_LIMIT);
	const Money proceeds = GetShareSaleProceeds(t, me, shares);
	if (_share_state.market_cash < proceeds) return CommandCost(STR_ERROR_SHARES_MARKET_FUNDS);
	if (proceeds < limit) return CommandCost(STR_ERROR_SHARES_PRICE_LIMIT);

	if (flags.Test(DoCommandFlag::Execute)) {
		_share_state.market_cash -= proceeds;
		t->share_intake += shares;
		TransferShares(t, me, SHARE_HOLDER_MARKET, shares);
		RecordShareMarketTrade(target, -static_cast<int64_t>(shares));
	}
	return CommandCost(ExpensesType::Other, -proceeds);
}

/**
 * Offer all holders of a public company a fixed price per share.
 * The stock market accepts at once for the shares it would not sell for less.
 * @param flags operation to perform
 * @param target company whose shares are wanted
 * @param price price per share
 * @param go_private take the company private once two thirds of its shares are reached
 * @return the cost of this operation or an error
 */
CommandCost CmdShareTenderCreate(DoCommandFlags flags, CompanyID target, Money price, bool go_private)
{
	const SharePropertyScope property;
	const Company *actor = GetShareTrader();
	const Company *t = Company::GetIfValid(target);
	if (actor == nullptr || t == nullptr || price <= 0 || price > Money{SHARE_MAX_TENDER_PRICE}) return CMD_ERROR;
	if (!t->shares_public) return CommandCost(STR_ERROR_SHARES_NOT_PUBLIC);
	/* Buying shares at a high price would move the money of the other owners to the company selling them. */
	if (!CanPayOutShareFunds(actor->index)) return CommandCost(STR_ERROR_SHARES_SUBSIDIARY_MONEY);

	const CompanyID me = actor->index;
	for (const ShareTender &other : _share_state.tenders) {
		if (other.offerer == me && other.target == target) return CommandCost(STR_ERROR_SHARES_TENDER_EXISTS);
	}

	const ShareTender tender{GetNextShareID(), me, target, price, go_private, SHARE_TENDER_MONTHS, t->shares.Get(SHARE_HOLDER_MARKET)};
	const Money funds = GetShareFunds(me);

	if (go_private) {
		if (!CanTradeDirectly() && HasOtherCompanyShareholders(t, me)) return CommandCost(STR_ERROR_SHARES_NO_DIRECT_TRADE);
		/* The shares the company holds itself are not forced from it. */
		const uint32_t missing = t->shares.Issued() - t->shares.Get(me) - (me == target ? 0 : t->shares.Get(target));
		if (price < GetShareMinimumPrivatisationPrice(t, tender.market_float)) return CommandCost(STR_ERROR_SHARES_PRICE_TOO_LOW);
		if (missing != 0 && (price > Money{INT64_MAX / 8 / missing} || funds < price * missing)) return CommandCost(STR_ERROR_SHARES_TENDER_FUNDS);
		if (!CanSqueezeOutShares(me, target)) return CommandCost(STR_ERROR_SHARES_PARENT_CYCLE);
	}

	const TenderSettlement plan = PlanTenderSettlement(tender, funds);
	if (flags.Test(DoCommandFlag::Execute)) {
		_share_state.next_id = tender.id + 1;
		_share_state.tenders.push_back(tender);
		/* Before the settlement, which may buy the shares of the player at once. */
		AddShareTenderNews(tender);
		ApplyTenderSettlement(tender, plan);
		InvalidateShareWindows();
	}
	return CommandCost(ExpensesType::Other, plan.cost + plan.market_payment);
}

/**
 * Accept a tender offer with some of your shares, or withdraw your own offer.
 * @param flags operation to perform
 * @param id the tender offer
 * @param action what to do
 * @param shares number of shares to sell, 0 for all
 * @return the cost of this operation or an error
 */
CommandCost CmdShareTenderRespond(DoCommandFlags flags, ShareOfferID id, ShareTenderAction action, uint32_t shares)
{
	const SharePropertyScope property;
	const Company *actor = GetShareTrader();
	if (actor == nullptr || action >= ShareTenderAction::End) return CMD_ERROR;

	auto it = std::ranges::find(_share_state.tenders, id, &ShareTender::id);
	if (it == _share_state.tenders.end()) return CommandCost(STR_ERROR_SHARES_NO_OFFER);
	const ShareTender tender = *it;

	const CompanyID me = actor->index;
	if (action == ShareTenderAction::Withdraw) {
		if (me != tender.offerer) return CommandCost(STR_ERROR_SHARES_NOT_YOUR_OFFER);
		if (flags.Test(DoCommandFlag::Execute)) {
			_share_state.tenders.erase(it);
			InvalidateShareWindows();
		}
		return CommandCost();
	}

	if (me == tender.offerer) return CommandCost(STR_ERROR_SHARES_NOT_YOUR_OFFER);
	if (!CanTradeDirectly()) return CommandCost(STR_ERROR_SHARES_NO_DIRECT_TRADE);
	Company *target = Company::Get(tender.target);
	if (shares == 0) shares = target->shares.Get(me);
	if (shares == 0 || target->shares.Get(me) < shares) return CommandCost(STR_ERROR_SHARES_NOT_ENOUGH);
	if (!CanReceiveShares(tender.offerer, me, tender.target, shares)) return CommandCost(STR_ERROR_SHARES_PARENT_CYCLE);

	/* The offering company may have got other shareholders since it made the offer. */
	if (!CanPayOutShareFunds(tender.offerer)) return CommandCost(STR_ERROR_SHARES_SUBSIDIARY_MONEY);

	if (tender.price > Money{INT64_MAX / 8 / shares}) return CommandCost(STR_ERROR_SHARES_TENDER_FUNDS);
	const Money payment = tender.price * shares;
	if (IsGivingAwayProperty(me, tender.target, shares, payment)) return CommandCost(STR_ERROR_SHARES_TOO_CHEAP);
	const std::optional<ShareTradePayments> market = GetShareTradePayments(target, tender.offerer, me, shares, payment);
	if (!market.has_value()) return CommandCost(STR_ERROR_SHARES_MARKET_PART);
	if (GetShareFunds(tender.offerer) < payment + market->buyer) return CommandCost(STR_ERROR_SHARES_TENDER_FUNDS);
	if (market->seller > GetShareFunds(me) + payment) return CommandCost(STR_ERROR_SHARES_MARKET_PART);

	if (flags.Test(DoCommandFlag::Execute)) {
		TransferShares(target, me, tender.offerer, shares);
		_share_state.market_cash += market->buyer + market->seller;
		SubtractMoneyFromCompany(tender.offerer, CommandCost(ExpensesType::Other, payment + market->buyer));

		/* This may have brought the offering company over the threshold for a squeeze-out. The price of the other
		 * holders follows from what companies have, so the seller has its money by then. The framework hands it over
		 * only after the command, therefore it is added for the time of the settlement. */
		Company *seller = Company::Get(me);
		const Money received = payment - market->seller;
		seller->money += received;
		const TenderSettlement plan = PlanTenderSettlement(tender, GetShareFunds(tender.offerer));
		ApplyTenderSettlement(tender, plan);
		if (plan.cost + plan.market_payment != 0) SubtractMoneyFromCompany(tender.offerer, CommandCost(ExpensesType::Other, plan.cost + plan.market_payment));
		seller->money -= received;
	}
	return CommandCost(ExpensesType::Other, market->seller - payment);
}

/**
 * Issue new shares to the stock market. The money goes to the company, and the holders own a smaller part of it.
 * @param flags operation to perform
 * @param shares number of new shares
 * @param min_total least acceptable money for them
 * @return the cost of this operation or an error
 */
CommandCost CmdShareIssue(DoCommandFlags flags, uint32_t shares, Money min_total)
{
	const SharePropertyScope property;
	Company *c = GetShareTrader();
	if (c == nullptr || shares == 0) return CMD_ERROR;
	if (!c->shares_public) return CommandCost(STR_ERROR_SHARES_NOT_PUBLIC);
	if (uint64_t{c->shares.Issued()} + shares > SHARES_MAX_ISSUED) return CommandCost(STR_ERROR_SHARES_TOO_MANY_SHARES);

	const CompanyID parent = GetParentCompany(c->index);
	if (parent != CompanyID::Invalid() && (c->share_issue_approver != parent || c->share_issue_approved < shares)) {
		return CommandCost(STR_ERROR_SHARES_ISSUE_APPROVAL);
	}

	if (shares > GetShareIntakeRoom(c)) return CommandCost(STR_ERROR_SHARES_INTAKE_LIMIT);

	const Money proceeds = GetShareIssueProceeds(c, shares);
	/* The money is rounded down, which many small issues must not turn into more shares for the same money. */
	if (proceeds < Money{SHARE_MIN_ISSUE_PROCEEDS}) return CommandCost(STR_ERROR_SHARES_ISSUE_TOO_SMALL);
	if (_share_state.market_cash < proceeds) return CommandCost(STR_ERROR_SHARES_MARKET_FUNDS);
	if (proceeds < min_total) return CommandCost(STR_ERROR_SHARES_PRICE_LIMIT);

	if (flags.Test(DoCommandFlag::Execute)) {
		if (parent != CompanyID::Invalid()) c->share_issue_approved -= shares;
		_share_state.market_cash -= proceeds;
		c->share_intake += shares;
		c->share_intake_issued += shares;
		IssueShares(c, shares);
	}
	return CommandCost(ExpensesType::Other, -proceeds);
}

/**
 * Issue new shares to the company itself, or to its parent. To itself no money moves, and the shares can be sold later.
 * The parent pays what new shares bring on the market.
 * @param flags operation to perform
 * @param target the company which issues the shares: yours, or a subsidiary of yours
 * @param shares number of new shares
 * @param max_total most the parent pays
 * @return the cost of this operation or an error
 */
CommandCost CmdShareAllot(DoCommandFlags flags, CompanyID target, uint32_t shares, Money max_total)
{
	const SharePropertyScope property;
	const Company *actor = GetShareTrader();
	Company *t = Company::GetIfValid(target);
	if (actor == nullptr || t == nullptr || shares == 0) return CMD_ERROR;
	if (uint64_t{t->shares.Issued()} + shares > SHARES_MAX_ISSUED) return CommandCost(STR_ERROR_SHARES_TOO_MANY_SHARES);

	const CompanyID me = actor->index;
	const CompanyID parent = GetParentCompany(target);
	const bool own = me == target;
	Money cost = 0;
	Money compensation = 0; // Paid by the parent to the market for new own shares.
	if (own) {
		/* Own shares get no dividend, so anybody else who holds shares would lose a part of theirs. */
		for (const ShareHolding &h : t->shares.Holdings()) {
			if (h.holder != target && h.holder != parent) return CommandCost(STR_ERROR_SHARES_ALLOT_HOLDERS);
		}
		if (parent != CompanyID::Invalid()) {
			if (uint64_t{2} * t->shares.Get(parent) <= uint64_t{t->shares.Issued()} + shares) return CommandCost(STR_ERROR_SHARES_ALLOT_CONTROL);
			if (t->share_issue_approver != parent || t->share_issue_approved < shares) return CommandCost(STR_ERROR_SHARES_ISSUE_APPROVAL);

			/* The own shares take from the part of the parent. Its other owners lose with it: companies cannot be made
			 * up for, and the market gets its part of the loss as when money leaves the parent. */
			if (HasOtherCompanyShareholders(Company::Get(parent), target)) return CommandCost(STR_ERROR_SHARES_ALLOT_PARENT_OWNERS);
			const uint32_t held = t->shares.Get(parent);
			const Money before = GetShareHoldingValue(t, held);
			const ShareRegister saved = t->shares;
			t->shares.Issue(target, shares);
			const Money after = GetShareHoldingValue(t, held);
			t->shares = saved;
			const Money lost = before > after ? before - after + 1 : Money{0}; // One more for what rounding hides.
			const std::optional<Money> part = GetShareMarketPayment(lost, GetShareMarketClaim(parent), 0);
			if (!part.has_value()) return CommandCost(STR_ERROR_SHARES_MARKET_PART);
			compensation = *part;
			if (compensation > GetShareFunds(parent)) return CommandCost(STR_ERROR_SHARES_OWN_FUNDS);
		}
	} else {
		if (parent != me) return CommandCost(STR_ERROR_SHARES_NOT_PARENT);
		cost = GetShareIssueProceeds(t, shares, me);
		if (cost < Money{SHARE_MIN_ISSUE_PROCEEDS}) return CommandCost(STR_ERROR_SHARES_ISSUE_TOO_SMALL);
		if (cost > GetShareFunds(me)) return CommandCost(STR_ERROR_SHARES_OWN_FUNDS);
		if (cost > max_total) return CommandCost(STR_ERROR_SHARES_PRICE_LIMIT);
		/* The money must arrive as a whole. */
		if (t->money > 0 && cost > Money{INT64_MAX} - t->money) return CommandCost(STR_ERROR_SHARES_PRICE_LIMIT);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		/* The market does not take more in a month because of shares which were issued in it. */
		t->share_intake_issued += shares;
		IssueShares(t, shares, me);
		if (own && parent != CompanyID::Invalid()) {
			t->share_issue_approved -= shares;
			t->share_own_allotted += shares;
			if (compensation != 0) {
				_share_state.market_cash += compensation;
				SubtractMoneyFromCompany(parent, CommandCost(ExpensesType::Other, compensation));
			}
		}
		if (!own) SubtractMoneyFromCompany(target, CommandCost(ExpensesType::Other, -cost));
	}
	return CommandCost(ExpensesType::Other, cost);
}

/**
 * Allow a company of which you are the parent to issue new shares.
 * @param flags operation to perform
 * @param target the subsidiary
 * @param shares number of new shares it may issue, 0 to withdraw the approval
 * @return the cost of this operation or an error
 */
CommandCost CmdShareIssueApprove(DoCommandFlags flags, CompanyID target, uint32_t shares)
{
	const Company *actor = GetShareTrader();
	Company *t = Company::GetIfValid(target);
	if (actor == nullptr || t == nullptr || shares > SHARES_MAX_ISSUED) return CMD_ERROR;
	if (GetParentCompany(target) != actor->index) return CommandCost(STR_ERROR_SHARES_NOT_PARENT);

	if (flags.Test(DoCommandFlag::Execute)) {
		t->share_issue_approved = shares;
		t->share_issue_approver = actor->index;
		AddShareIssueApprovalNews(target, shares);
		InvalidateShareWindows();
	}
	return CommandCost();
}

/**
 * Send the money of a request which has passed, and end the request.
 * @param request The request, a copy as it is removed from the list.
 * @return An error when the money is not there any more, otherwise success.
 */
static CommandCost CheckShareMoneyRequest(const ShareMoneyRequest request)
{
	const std::optional<Money> market = GetShareTransferPayment(request.sender, request.dest, request.amount);
	if (!market.has_value()) return CommandCost(STR_ERROR_SHARES_MARKET_PART);
	if (request.amount + *market > GetShareFunds(request.sender)) return CommandCost(STR_ERROR_INSUFFICIENT_FUNDS);
	return CommandCost();
}

/** Carry out a money request which has passed and been checked with #CheckShareMoneyRequest. */
static void ExecuteShareMoneyRequest(const ShareMoneyRequest request)
{
	std::erase_if(_share_state.money_requests, [&](const ShareMoneyRequest &r) { return r.id == request.id; });
	const Money market = GetShareTransferPayment(request.sender, request.dest, request.amount).value_or(0);
	_share_state.market_cash += market;
	SubtractMoneyFromCompany(request.sender, CommandCost(ExpensesType::Other, request.amount + market));
	SubtractMoneyFromCompany(request.dest, CommandCost(ExpensesType::Other, -request.amount));
	AddShareMoneySentNews(request);
}

/**
 * Ask the shareholders to agree that your company sends money, or withdraw that.
 * @param flags operation to perform
 * @param dest company to receive the money
 * @param amount the money, 0 to withdraw the open request
 * @param with_parent the request comes from a player of the parent company, which agrees with it
 * @return the cost of this operation or an error
 */
static CommandCost DoShareMoneyRequest(DoCommandFlags flags, CompanyID dest, Money amount, bool with_parent)
{
	const Company *c = GetShareTrader();
	if (c == nullptr || amount < 0) return CMD_ERROR;
	const CompanyID me = c->index;
	auto mine = [me](const ShareMoneyRequest &r) { return r.sender == me; };

	if (amount == 0) {
		if (std::ranges::none_of(_share_state.money_requests, mine)) return CommandCost(STR_ERROR_SHARES_NO_OFFER);
		if (flags.Test(DoCommandFlag::Execute)) {
			std::erase_if(_share_state.money_requests, mine);
			InvalidateShareWindows();
		}
		return CommandCost();
	}

	if (!_settings_game.economy.give_money || !Company::IsValidID(dest) || dest == me) return CMD_ERROR;
	if (CanPayOutShareFunds(me)) return CommandCost(STR_ERROR_SHARES_NO_VOTE_NEEDED);
	ShareMoneyRequest request{GetNextShareID(), me, dest, amount, {}};
	const CommandCost ready = CheckShareMoneyRequest(request);
	if (ready.Failed()) return ready;
	if (with_parent) {
		const CompanyID parent = GetParentCompany(me);
		if (parent == CompanyID::Invalid() || !IsShareParentPlayer(parent, me)) return CommandCost(STR_ERROR_SHARES_NOT_PARENT);
		request.approved.push_back(parent);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		_share_state.next_id = request.id + 1;
		std::erase_if(_share_state.money_requests, mine);
		if (IsShareMoneyVotePassed(request)) {
			ExecuteShareMoneyRequest(request);
		} else {
			_share_state.money_requests.push_back(request);
			AddShareMoneyRequestNews(request);
		}
		InvalidateShareWindows();
	}
	return CommandCost();
}

/** Ask the shareholders to agree that your company sends money. @copydoc DoShareMoneyRequest */
CommandCost CmdShareMoneyRequest(DoCommandFlags flags, CompanyID dest, Money amount)
{
	return DoShareMoneyRequest(flags, dest, amount, false);
}

/** As #CmdShareMoneyRequest, for a player of the parent company, which agrees at the same time. @copydoc DoShareMoneyRequest */
CommandCost CmdShareMoneyRequestAsParent(DoCommandFlags flags, CompanyID dest, Money amount)
{
	return DoShareMoneyRequest(flags, dest, amount, true);
}

/**
 * Vote for a money request with the shares your company holds. It is carried out once two thirds are reached.
 * @param flags operation to perform
 * @param id the request
 * @return the cost of this operation or an error
 */
CommandCost CmdShareMoneyApprove(DoCommandFlags flags, ShareOfferID id)
{
	const Company *actor = GetShareTrader();
	if (actor == nullptr) return CMD_ERROR;

	auto it = std::ranges::find(_share_state.money_requests, id, &ShareMoneyRequest::id);
	if (it == _share_state.money_requests.end()) return CommandCost(STR_ERROR_SHARES_NO_OFFER);
	const CompanyID me = actor->index;
	if (me == it->sender || Company::Get(it->sender)->shares.Get(me) == 0 || std::ranges::find(it->approved, me) != it->approved.end()) {
		return CommandCost(STR_ERROR_SHARES_NOT_YOUR_OFFER);
	}

	ShareMoneyRequest request = *it;
	request.approved.push_back(me);
	const bool passed = _settings_game.economy.give_money && IsShareMoneyVotePassed(request);
	if (passed) {
		const CommandCost ready = CheckShareMoneyRequest(request);
		if (ready.Failed()) return ready;
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		if (passed) {
			ExecuteShareMoneyRequest(request);
		} else {
			it->approved.push_back(me);
		}
		InvalidateShareWindows();
	}
	return CommandCost();
}

/**
 * Set which part of the quarterly profit is to be paid to the other shareholders. The paid rate follows slowly.
 * @param flags operation to perform
 * @param percent percentage, 0 to 100
 * @return the cost of this operation or an error
 */
CommandCost CmdShareSetDividend(DoCommandFlags flags, uint8_t percent)
{
	Company *c = GetShareTrader();
	if (c == nullptr || percent > 100) return CMD_ERROR;

	if (flags.Test(DoCommandFlag::Execute)) {
		c->dividend_rate = percent;
		InvalidateShareWindows();
		CompanyAdminUpdate(c);
	}
	return CommandCost();
}

/**
 * Found a new company of which your company holds every share. The capital comes from your own money, and the new
 * company starts without a loan, so nothing appears out of nowhere.
 * @param flags operation to perform
 * @param capital money the new company starts with
 * @return the cost of this operation or an error
 */
CommandCost CmdShareFoundSubsidiary(DoCommandFlags flags, Money capital)
{
	const Company *parent = GetShareTrader();
	if (parent == nullptr || capital <= 0) return CMD_ERROR;
	if (!Company::CanAllocateItem()) return CommandCost(STR_ERROR_SHARES_TOO_MANY_COMPANIES);
	if (capital > GetShareFunds(parent->index)) return CommandCost(STR_ERROR_SHARES_OWN_FUNDS);

	if (flags.Test(DoCommandFlag::Execute)) FoundShareSubsidiary(parent->index, capital);
	return CommandCost(ExpensesType::Other, capital);
}

/**
 * Found a new company which is wholly owned by another one. The capital is not taken from the parent here.
 * @param owner The parent company.
 * @param capital Money the new company starts with, without any loan.
 * @return The new company.
 */
Company *FoundShareSubsidiary(CompanyID owner, Money capital)
{
	Company *c = DoStartupNewCompany(DSNC_NONE);
	assert(c != nullptr);
	/* Instead of the loan every new company starts with. */
	c->money = capital;
	c->current_loan = 0;
	c->settings = Company::Get(owner)->settings;
	TransferShares(c, c->index, owner, c->shares.Issued());

	if (_network_server) {
		NetworkAdminCompanyNew(c);
		NetworkServerNewCompany(c, nullptr);
		/* Keep strangers out, the players of the parent company need no password. */
		NetworkServerInheritCompanyPassword(owner, c->index);
	}
	InvalidateWindowData(WindowClass::CompanyLeague, 0, 0);
	InvalidateShareWindows();
	return c;
}

/**
 * Move the players who belong to a wholly owned subsidiary to the spectators. They can only return with the password,
 * which the server replaces.
 * @param flags operation to perform
 * @param target the subsidiary
 * @return the cost of this operation or an error
 */
CommandCost CmdShareEvict(DoCommandFlags flags, CompanyID target)
{
	const Company *actor = GetShareTrader();
	if (actor == nullptr || !Company::IsValidHumanID(target)) return CMD_ERROR;
	if (target == actor->index || !HasFullShareControl(actor->index, target)) return CommandCost(STR_ERROR_SHARES_NO_CONTROL);

	if (flags.Test(DoCommandFlag::Execute)) {
		ForgetShareHome(target);
		if (_network_server) NetworkServerEvictShareHome(target);
	}
	return CommandCost();
}
