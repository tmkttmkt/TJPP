/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file share.cpp The ledger of who holds the shares of which company. */

#include "stdafx.h"
#include "company_base.h"
#include "company_func.h"
#include "network/network.h"
#include "network/network_func.h"
#include "debug.h"
#include "share_base.h"
#include "share_func.h"
#include "share_gui.h"
#include "settings_type.h"
#include "window_func.h"

#include "table/strings.h"

#include "safeguards.h"

ShareState _share_state; ///< Share trading state which does not belong to a single company.

/**
 * The company this player belongs to by their own right. Local to this computer, not part of the game state.
 */
static CompanyID _share_home = CompanyID::Invalid();

/** Reset the share state for a new or newly loaded game. */
void InitializeShares()
{
	_share_state = {};
	_share_home = CompanyID::Invalid();
}

/**
 * Test whether a player of a company may also play another one: the company itself and everything below it.
 * @param home Company the player belongs to.
 * @param company Company the player wants to play.
 * @return True if no password is needed.
 */
bool IsInShareGroup(CompanyID home, CompanyID company)
{
	if (!Company::IsValidID(home) || !Company::IsValidID(company)) return false;
	if (home == company) return true;
	if (!_settings_game.economy.allow_shares) return false;

	for (uint i = 0; i < MAX_COMPANIES; i++) {
		company = GetParentCompany(company);
		if (company == CompanyID::Invalid()) return false;
		if (company == home) return true;
	}
	return false;
}

/**
 * Test whether the players of a company have the full say over another one: it is the company itself, or every share
 * on every step of the chain of parents up to \a home belongs to the next company of that chain.
 * @param home Company the player belongs to.
 * @param company Company the player plays.
 * @return True if nothing is held back from the player.
 */
bool HasFullShareControl(CompanyID home, CompanyID company)
{
	if (!Company::IsValidID(home) || !Company::IsValidID(company)) return false;
	if (home == company) return true;
	if (!_settings_game.economy.allow_shares) return false;

	for (uint i = 0; i < MAX_COMPANIES; i++) {
		const CompanyID parent = GetParentCompany(company);
		if (parent == CompanyID::Invalid() || Company::Get(company)->shares.Get(parent) < Company::Get(company)->shares.Issued()) return false;
		if (parent == home) return true;
		company = parent;
	}
	return false;
}

/**
 * Test whether a player of a parent company is a mere guest in one of the companies below it, because others hold
 * shares somewhere on the way.
 * @param home Company the player belongs to.
 * @param company Company the player plays.
 * @return True if some actions are refused to the player.
 */
bool IsRestrictedShareGuest(CompanyID home, CompanyID company)
{
	return IsInShareGroup(home, company) && !HasFullShareControl(home, company);
}

/**
 * Test whether a command is one which a guest, see #IsRestrictedShareGuest, may not give. These change who the company
 * is, who may join it, who owns it, or take its money. The dividend rate is not one of them.
 * @param cmd The command.
 * @return True if guests may not give it.
 */
bool IsShareGuestForbiddenCommand(Commands cmd)
{
	switch (cmd) {
		case Commands::RenameCompany:
		case Commands::RenamePresident:
		case Commands::SetCompanyManagerFace:
		case Commands::SetCompanyColour:
		case Commands::SetCompanyRGBColour:
		case Commands::CompanyAllowListControl:
		case Commands::GiveMoney:
		case Commands::ShareOfferCreate:
		case Commands::ShareOfferRespond:
		case Commands::SharePublish:
		case Commands::ShareMarketTrade:
		case Commands::ShareTenderCreate:
		case Commands::ShareTenderRespond:
		case Commands::ShareFoundSubsidiary:
		case Commands::ShareEvict:
		case Commands::ShareIssue:
		case Commands::ShareIssueApprove:
		case Commands::ShareMoneyRequest:
		case Commands::ShareMoneyApprove:
			return true;

		default:
			return false;
	}
}

/**
 * Test a command of the local player against the rules which depend on who the player is, and so cannot be part of the
 * command itself. The server applies the same rules to the commands of its clients.
 * @param cmd The command the local player wants to give for #_local_company.
 * @return The reason to refuse it, or STR_NULL.
 */
StringID GetShareCommandRefusal(Commands cmd)
{
	if (!_settings_game.economy.allow_shares) return STR_NULL;
	if (IsShareCommandRefused(cmd, GetShareHome(), _local_company)) return STR_ERROR_SHARES_GUEST;
	if (cmd == Commands::ShareFoundSubsidiary && _networking && NetworkMaxCompaniesReached()) return STR_ERROR_SHARES_TOO_MANY_COMPANIES;
	return STR_NULL;
}

/** Shares of a company which companies hold, itself included. These are the ones which vote. */
static uint32_t GetShareCompanyHeld(const Company *c)
{
	return c->shares.Issued() - c->shares.Get(SHARE_HOLDER_MARKET);
}

/** Test whether \a shares are two thirds of the shares of a company which companies hold. */
static bool IsTwoThirdsOfCompanyShares(const Company *c, uint32_t shares)
{
	const uint32_t total = GetShareCompanyHeld(c);
	return total != 0 && IsShareTwoThirds(shares, total);
}

/**
 * Test whether a company may pay out money other than as dividends without asking anybody. That is so when it holds
 * two thirds of its own shares which the market does not hold, or when one company holds all of its shares for which
 * this is so, and so on upwards. Otherwise the money belongs partly to other companies. The part of the market is paid
 * with every transfer, see #GetShareTransferPayment.
 * @param company The company.
 * @return True if the money may be given away.
 */
bool CanPayOutShareFunds(CompanyID company)
{
	if (!_settings_game.economy.allow_shares) return true;

	for (uint i = 0; i < MAX_COMPANIES; i++) {
		const Company *c = Company::GetIfValid(company);
		if (c == nullptr) return false;
		if (IsTwoThirdsOfCompanyShares(c, c->shares.Get(company))) return true;
		const auto &holdings = c->shares.Holdings();
		if (holdings.size() != 1 || holdings[0].holder >= MAX_COMPANIES) return false;
		company = holdings[0].holder;
	}
	return false;
}

/**
 * Sum of the votes for a money request: the shares of the sender itself and those of the holders which agreed.
 * @param request The request.
 * @return The number of shares.
 */
uint32_t GetShareMoneyVotes(const ShareMoneyRequest &request)
{
	const Company *c = Company::GetIfValid(request.sender);
	if (c == nullptr) return 0;
	uint32_t shares = c->shares.Get(request.sender);
	for (CompanyID holder : request.approved) {
		if (holder != request.sender) shares += c->shares.Get(holder);
	}
	return shares;
}

/** Test whether a money request has two thirds of the shares which companies hold behind it. */
bool IsShareMoneyVotePassed(const ShareMoneyRequest &request)
{
	const Company *c = Company::GetIfValid(request.sender);
	return c != nullptr && IsTwoThirdsOfCompanyShares(c, GetShareMoneyVotes(request));
}

/**
 * Test whether a player belongs to a parent company which alone decides about the money of a company below it, with
 * two thirds of the shares which companies hold on every step of the chain. A company which still holds shares of its
 * own has a part in its money which nobody can pay it for, so its players must ask for the transfer themselves.
 * @param home Company the player belongs to.
 * @param company Company the player plays.
 * @return True if the player may ask for money transfers in the name of the parent.
 */
bool IsShareParentPlayer(CompanyID home, CompanyID company)
{
	if (!_settings_game.economy.allow_shares || home == company || !Company::IsValidID(home)) return false;

	for (uint i = 0; i < MAX_COMPANIES; i++) {
		const CompanyID parent = GetParentCompany(company);
		if (parent == CompanyID::Invalid()) return false;
		const Company *c = Company::Get(company);
		if (c->shares.Get(company) != 0 || !IsTwoThirdsOfCompanyShares(c, c->shares.Get(parent))) return false;
		if (parent == home) return true;
		company = parent;
	}
	return false;
}

/**
 * Test whether a command is refused because of who the player is. This cannot be part of the command itself.
 * @param cmd The command.
 * @param home Company the player belongs to.
 * @param company Company the player gives the command for.
 * @return True if the player may not give it.
 */
bool IsShareCommandRefused(Commands cmd, CompanyID home, CompanyID company)
{
	/* This one carries the agreement of the parent, so only its players may give it. */
	if (cmd == Commands::ShareMoneyRequestAsParent) return !IsShareParentPlayer(home, company);
	return IsShareGuestForbiddenCommand(cmd) && IsRestrictedShareGuest(home, company);
}

/**
 * Nobody belongs to a company anymore, either because its players were removed or because the company is a new one with
 * the number of a company which ceased to exist.
 * @param company The company.
 */
void ForgetShareHome(CompanyID company)
{
	if (_share_home == company) _share_home = CompanyID::Invalid();
}

/**
 * Remember which company the local player belongs to.
 * @param company Company the local player switches to.
 */
void NoteShareHome(CompanyID company)
{
	if (Company::IsValidID(company) && !IsInShareGroup(_share_home, company)) _share_home = company;
}

/** Get the company the local player belongs to. */
CompanyID GetShareHome()
{
	return Company::IsValidID(_share_home) ? _share_home : _local_company;
}

/**
 * Get the company which holds the majority of the shares of another company.
 * @param company The possible subsidiary.
 * @return The parent company, or CompanyID::Invalid().
 */
CompanyID GetParentCompany(CompanyID company)
{
	const Company *c = Company::GetIfValid(company);
	if (c == nullptr) return CompanyID::Invalid();

	for (const ShareHolding &h : c->shares.Holdings()) {
		if (h.holder != company && h.holder < MAX_COMPANIES && uint64_t{2} * h.shares > c->shares.Total()) return h.holder;
	}
	return CompanyID::Invalid();
}

/**
 * Test whether a holder may receive more shares of a company without becoming the parent of one of its own parents.
 * @param holder Receiver of the shares.
 * @param target Company whose shares are received.
 * @param shares Number of additional shares.
 * @return True if no parent cycle would be created.
 */
bool CanReceiveShares(CompanyID holder, CompanyID target, uint32_t shares)
{
	if (holder == target || holder >= MAX_COMPANIES) return true;

	const Company *c = Company::GetIfValid(target);
	if (c == nullptr) return false;
	if ((static_cast<uint64_t>(c->shares.Get(holder)) + shares) * 2 <= c->shares.Total()) return true;

	/* The holder becomes the parent, so the target must not be above it already. */
	CompanyID ancestor = holder;
	for (uint i = 0; i < MAX_COMPANIES && ancestor != CompanyID::Invalid(); i++) {
		if (ancestor == target) return false;
		ancestor = GetParentCompany(ancestor);
	}
	return true;
}

/**
 * Get the money a company may use to pay for shares. Borrowed money does not count, as with giving money. Otherwise
 * a company could move its loan to another company with a share deal and then let itself go bankrupt.
 * @param company The paying company.
 * @return The money, zero when everything is borrowed or the company does not exist.
 */
Money GetShareFunds(CompanyID company)
{
	const Company *c = Company::GetIfValid(company);
	if (c == nullptr) return 0;
	return std::max<Money>(c->money - c->current_loan, 0);
}

/**
 * Test whether a company other than the issuer of the shares or the given company holds shares.
 * @param target Company whose shares are looked at.
 * @param except Company which is not counted.
 * @return True if there is such a holder.
 */
bool HasOtherCompanyShareholders(const Company *target, CompanyID except)
{
	for (const ShareHolding &h : target->shares.Holdings()) {
		if (h.holder != except && h.holder != SHARE_HOLDER_MARKET) return true;
	}
	return false;
}

/**
 * Follow up on a change of the shares of a company.
 * @param target The company.
 * @param old_parent Its parent before the change.
 */
static void OnSharesChanged(Company *target, CompanyID old_parent)
{
	/* The votes were collected for the holdings as they were. */
	std::erase_if(_share_state.money_requests, [&](const ShareMoneyRequest &request) { return request.sender == target->index; });

	const CompanyID parent = GetParentCompany(target->index);
	if (parent != old_parent) {
		/* An approval only counts as long as the company which gave it is the parent. */
		target->share_issue_approved = 0;
		target->share_issue_approver = CompanyID::Invalid();
	}

	InvalidateWindowData(WindowClass::Company, target->index);
	InvalidateShareWindows();
	CompanyAdminUpdate(target);
}

/**
 * Move shares between holders and refresh the displays. All checks must have been made before.
 * @param target Company whose shares are moved.
 * @param from Current holder.
 * @param to New holder.
 * @param shares Number of shares.
 */
void TransferShares(Company *target, CompanyID from, CompanyID to, uint32_t shares)
{
	const CompanyID old_parent = GetParentCompany(target->index);
	[[maybe_unused]] const bool moved = target->shares.Move(from, to, shares);
	assert(moved);
	OnSharesChanged(target, old_parent);
}

/**
 * Issue new shares of a company to the stock market. Open offers were made for a smaller number of shares, so they end.
 * All checks must have been made before.
 * @param target The company.
 * @param shares Number of new shares.
 */
void IssueShares(Company *target, uint32_t shares)
{
	const CompanyID old_parent = GetParentCompany(target->index);
	[[maybe_unused]] const bool issued = target->shares.Issue(SHARE_HOLDER_MARKET, shares);
	assert(issued);
	std::erase_if(_share_state.offers, [&](const ShareOffer &offer) { return offer.target == target->index; });
	std::erase_if(_share_state.tenders, [&](const ShareTender &tender) { return tender.target == target->index; });
	OnSharesChanged(target, old_parent);
}

/**
 * Handle the shares and offers of a company which ceases to exist.
 * Its own shares vanish. Shares it holds go to the stock market, without payment. Giving them back to the issuing
 * company would let it sell them again, and so turn the money a bankrupt company paid for them into its own.
 * @param old_owner The company which is removed.
 * @param new_owner The company which takes over all of its property without paying a price (merging by the server),
 *                  or INVALID_OWNER. A company which pays for a bankrupt one does not get the shares.
 */
void RemoveCompanyFromShares(CompanyID old_owner, CompanyID new_owner)
{
	Company *old_company = Company::GetIfValid(old_owner);
	if (old_company == nullptr) return;

	std::erase_if(_share_state.offers, [&](const ShareOffer &offer) {
		return offer.seller == old_owner || offer.buyer == old_owner || offer.target == old_owner;
	});
	std::erase_if(_share_state.tenders, [&](const ShareTender &tender) {
		return tender.offerer == old_owner || tender.target == old_owner;
	});
	std::erase_if(_share_state.money_requests, [&](const ShareMoneyRequest &request) {
		return request.sender == old_owner || request.dest == old_owner;
	});

	/* The shares of the removed company vanish with it, which also ends its place in any chain of parents. */
	old_company->shares.Reset(old_owner);
	old_company->shares_public = false;

	const bool has_buyer = new_owner != old_owner && Company::IsValidID(new_owner);
	for (Company *c : Company::Iterate()) {
		if (c->index == old_owner) continue;
		const uint32_t shares = c->shares.Get(old_owner);
		if (shares == 0) continue;
		const CompanyID to = has_buyer && CanReceiveShares(new_owner, c->index, shares) ? new_owner : SHARE_HOLDER_MARKET;
		TransferShares(c, old_owner, to, shares);
	}
	InvalidateShareWindows();
}

/**
 * Turn the 25% slots of the old share system into shares.
 * Slots which would make two companies parents of each other stay with the issuing company.
 */
void ConvertLegacyShares()
{
	for (Company *c : Company::Iterate()) {
		c->shares.Reset(c->index);
		c->shares_public = false;
		c->dividend_rate = 0;
		c->dividend_paid = 0;
	}

	for (Company *c : Company::Iterate()) {
		for (CompanyID &owner : c->share_owners) {
			if (owner != c->index && Company::IsValidID(owner) && CanReceiveShares(owner, c->index, SHARES_PER_LEGACY_SLOT)) {
				c->shares.Move(c->index, owner, SHARES_PER_LEGACY_SLOT);
			}
			owner = INVALID_OWNER;
		}
	}
}

/**
 * Make up what a savegame from before the monthly figures and paid dividend rates does not have.
 */
void MigrateShareMarket()
{
	for (Company *c : Company::Iterate()) {
		/* Public companies paid nothing unless told to, which would now mean the lowest price for their own shares. */
		if (c->shares_public && c->dividend_rate == 0) c->dividend_rate = SHARE_LISTING_DIVIDEND;
		c->dividend_paid = c->dividend_rate * SHARE_DIVIDEND_UNITS;
		InitShareHistory(c);
	}
}

/** Check the share data of a loaded savegame. */
void AfterLoadShares()
{
	for (Company *c : Company::Iterate()) {
		/* Total() is checked first: Move() relies on the holdings being consistent. */
		bool valid = c->shares.Total() != 0 && c->shares.Total() <= SHARES_MAX_ISSUED;
		uint16_t previous_holder = 0;
		bool first = true;
		for (const ShareHolding &h : c->shares.Holdings()) {
			if (h.shares == 0 || (!first && h.holder.base() <= previous_holder)) valid = false;
			if (h.holder != SHARE_HOLDER_MARKET && !Company::IsValidID(h.holder)) valid = false;
			previous_holder = h.holder.base();
			first = false;
		}
		if (!valid) {
			Debug(sl, 0, "Invalid share register of company {}, returning all shares to it", c->index + 1);
			c->shares.Reset(c->index);
		}
		std::fill(c->share_owners.begin(), c->share_owners.end(), INVALID_OWNER);

		if (c->dividend_rate > 100) c->dividend_rate = 0;
		c->dividend_paid = std::min<uint32_t>(c->dividend_paid, 100 * SHARE_DIVIDEND_UNITS);
		c->share_mood = Clamp(c->share_mood, -1000, 10000);
		c->share_bubble = Clamp(c->share_bubble, 0, 10000);
		if (c->share_history.size() > SHARE_HISTORY_MONTHS) c->share_history.resize(SHARE_HISTORY_MONTHS);
	}

	/* A company must not be above itself. The majority which closes such a circle goes back to the issuing company. */
	for (Company *c : Company::Iterate()) {
		CompanyID ancestor = GetParentCompany(c->index);
		for (uint i = 0; i < MAX_COMPANIES && ancestor != CompanyID::Invalid(); i++) {
			if (ancestor == c->index) {
				const CompanyID parent = GetParentCompany(c->index);
				Debug(sl, 0, "Company {} is its own parent, returning the shares of company {} to it", c->index + 1, parent + 1);
				c->shares.Move(parent, c->index, c->shares.Get(parent));
				break;
			}
			ancestor = GetParentCompany(ancestor);
		}
	}

	if (_share_state.market_cash < 0) _share_state.market_cash = 0;
	_share_state.wave = Clamp(_share_state.wave, -1000, 10000);
	std::erase_if(_share_state.offers, [](const ShareOffer &offer) {
		return !Company::IsValidID(offer.seller) || !Company::IsValidID(offer.buyer) || !Company::IsValidID(offer.target) ||
				offer.seller == offer.buyer || offer.shares == 0 || offer.shares > Company::Get(offer.target)->shares.Issued() || offer.price < 0;
	});
	std::erase_if(_share_state.tenders, [](const ShareTender &tender) {
		return !Company::IsValidID(tender.offerer) || !Company::IsValidID(tender.target) ||
				tender.price <= 0 || tender.price > Money{SHARE_MAX_TENDER_PRICE} ||
				tender.months_left == 0 || tender.months_left > SHARE_TENDER_MONTHS || tender.market_float > Company::Get(tender.target)->shares.Issued();
	});
	std::erase_if(_share_state.money_requests, [](const ShareMoneyRequest &request) {
		return !Company::IsValidID(request.sender) || !Company::IsValidID(request.dest) || request.sender == request.dest || request.amount <= 0;
	});
	for (ShareMoneyRequest &request : _share_state.money_requests) {
		std::erase_if(request.approved, [](CompanyID holder) { return !Company::IsValidID(holder); });
	}
}

/**
 * Get the holdings of a company in the form of the old share system, rounded down to 25% steps.
 * @param c The company.
 * @return The slots, with INVALID_OWNER for unused ones.
 */
std::array<CompanyID, MAX_COMPANY_SHARE_OWNERS> GetLegacyShareOwners(const Company *c)
{
	std::array<CompanyID, MAX_COMPANY_SHARE_OWNERS> result;
	result.fill(INVALID_OWNER);

	size_t slot = 0;
	for (const ShareHolding &h : c->shares.Holdings()) {
		if (h.holder == c->index || h.holder >= MAX_COMPANIES) continue;
		const uint quarters = static_cast<uint>(uint64_t{h.shares} * 4 / c->shares.Total());
		for (uint i = 0; i < quarters && slot < result.size(); i++) result[slot++] = h.holder;
	}
	return result;
}
