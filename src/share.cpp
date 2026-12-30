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
#include "company_gui.h"
#include "date_func.h"
#include "economy_type.h"
#include "network/network.h"
#include "network/network_base.h"
#include "network/network_func.h"
#include "debug.h"
#include "infrastructure_func.h"
#include "share_base.h"
#include "share_func.h"
#include "share_gui.h"
#include "settings_type.h"
#include "window_func.h"

#include <map>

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
	ResetSharePropertyDisplay();
	_share_home = CompanyID::Invalid();
	RebuildInfraAgreements();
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

/** Own shares of a company which were issued with the agreement of its parent, see #Company::share_own_allotted. */
static uint32_t GetShareAllotted(const Company *c)
{
	return std::min(c->share_own_allotted, c->shares.Get(c->index));
}

/**
 * Test whether the players of a company have the full say over another one: it is the company itself, or every share
 * on every step of the chain of parents up to \a home belongs to the next company of that chain. Own shares of a
 * company count against this, except those which the parent agreed to have issued to it.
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
		if (parent == CompanyID::Invalid()) return false;
		const Company *c = Company::Get(company);
		if (uint64_t{c->shares.Get(parent)} + GetShareAllotted(c) < c->shares.Total()) return false;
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
		case Commands::ShareAllot:
		case Commands::ShareIssueApprove:
		case Commands::ShareMoneyRequest:
		case Commands::ShareMoneyApprove:
		case Commands::AssetSpinoff:
		case Commands::AssetTransfer:
		case Commands::AssetOfferRespond:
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
	if ((cmd == Commands::ShareFoundSubsidiary || cmd == Commands::AssetSpinoff) && _networking && NetworkMaxCompaniesReached()) return STR_ERROR_SHARES_TOO_MANY_COMPANIES;
	return STR_NULL;
}

/**
 * Most shares of a company the stock market takes in a month: 5% of them, and as much as a tenth of the dividend rate
 * on top, so between 5% and 15%. Going public, the company selling its own shares, new shares and other holders selling
 * all count towards it.
 * @param issued Issued shares of the company.
 * @param paid Paid dividend rate, in units of 1 / #SHARE_DIVIDEND_UNITS percent.
 * @return The number of shares.
 */
uint32_t GetShareIntakeLimit(uint32_t issued, uint32_t paid)
{
	static constexpr uint64_t UNITS = SHARE_DIVIDEND_UNITS;
	const uint64_t part = 500 * UNITS + 10 * std::min<uint64_t>(paid, 100 * UNITS);
	return static_cast<uint32_t>(issued * part / (10000 * UNITS));
}

/**
 * Shares of a company the stock market still takes this month.
 * @param c The company.
 * @param paid Paid dividend rate to count with.
 * @return The number of shares.
 */
uint32_t GetShareIntakeRoom(const Company *c, uint32_t paid)
{
	/* New shares of this month do not raise the limit of this month. */
	const uint32_t issued = c->shares.Issued() - std::min(c->share_intake_issued, c->shares.Issued());
	const int64_t room = int64_t{GetShareIntakeLimit(issued, paid)} - c->share_intake;
	return static_cast<uint32_t>(Clamp<int64_t>(room, 0, SHARES_MAX_ISSUED));
}

/** Shares of a company the stock market still takes this month at its dividend rate of now. */
uint32_t GetShareIntakeRoom(const Company *c)
{
	return GetShareIntakeRoom(c, c->dividend_paid);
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
		const uint32_t allotted = GetShareAllotted(c);
		CompanyID only = CompanyID::Invalid();
		for (const ShareHolding &h : c->shares.Holdings()) {
			if (h.holder == company && h.shares == allotted && allotted != 0) continue;
			if (only != CompanyID::Invalid()) return false;
			only = h.holder;
		}
		if (only >= MAX_COMPANIES) return false;
		company = only;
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
	for (auto it = request.approved.begin(); it != request.approved.end(); ++it) {
		/* Each company has one vote, also when the list names it twice. */
		if (*it != request.sender && std::find(request.approved.begin(), it, *it) == it) shares += c->shares.Get(*it);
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
		const uint32_t allotted = GetShareAllotted(c);
		if (c->shares.Get(company) != allotted || !IsShareTwoThirds(c->shares.Get(parent), GetShareCompanyHeld(c) - allotted)) return false;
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
	if (_networking) {
		const NetworkClientInfo *ci = NetworkClientInfo::GetByClientID(_network_own_client_id);
		if (ci != nullptr) return Company::IsValidID(ci->share_home) ? ci->share_home : _local_company;
	}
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
 * Find the companies of which some share can be traced to the stock market or to a company's own shares, through the
 * companies holding it. The others hold each other with nothing left for anybody outside; what they are worth is not
 * determined then.
 * @return For each company number, whether it is one of the former. True for unused numbers.
 */
static std::array<bool, MAX_COMPANIES> GetShareOpenCompanies()
{
	std::array<bool, MAX_COMPANIES> open;
	open.fill(true);
	std::vector<const Company *> closed;
	for (const Company *c : Company::Iterate()) {
		if (c->shares.Get(c->index) != 0 || c->shares.Get(SHARE_HOLDER_MARKET) != 0) continue;
		open[c->index.base()] = false;
		closed.push_back(c);
	}

	bool changed = true;
	while (changed) {
		changed = false;
		for (const Company *c : closed) {
			if (open[c->index.base()]) continue;
			for (const ShareHolding &h : c->shares.Holdings()) {
				if (h.holder >= MAX_COMPANIES || !open[h.holder.base()]) continue;
				open[c->index.base()] = true;
				changed = true;
				break;
			}
		}
	}
	return open;
}

/** Test whether every company has a share which leads out of the holdings of companies, see #GetShareOpenCompanies. */
bool IsShareStructureOpen()
{
	return std::ranges::all_of(GetShareOpenCompanies(), [](bool open) { return open; });
}

/** Test whether the holder is not below the target, so that it can become its parent. */
static bool CanBecomeShareParent(CompanyID holder, CompanyID target)
{
	CompanyID ancestor = holder;
	for (uint i = 0; i < MAX_COMPANIES && ancestor != CompanyID::Invalid(); i++) {
		if (ancestor == target) return false;
		ancestor = GetParentCompany(ancestor);
	}
	return true;
}

/**
 * Test whether a holder may receive more shares of a company: it must not become the parent of one of its own parents,
 * and no group of companies may come to hold all of its own shares.
 * @param holder Receiver of the shares.
 * @param from Holder of the shares so far.
 * @param target Company whose shares are received.
 * @param shares Number of additional shares.
 * @return True if the shares can move.
 */
bool CanReceiveShares(CompanyID holder, CompanyID from, CompanyID target, uint32_t shares)
{
	/* The market and the company itself are outside the holdings of companies. */
	if (holder == target || holder >= MAX_COMPANIES) return true;

	Company *c = Company::GetIfValid(target);
	if (c == nullptr) return false;
	if ((static_cast<uint64_t>(c->shares.Get(holder)) + shares) * 2 > c->shares.Total() && !CanBecomeShareParent(holder, target)) return false;

	const ShareRegister saved = c->shares;
	/* Without enough shares nothing moves; the caller reports that on its own. */
	const bool open = !c->shares.Move(from, holder, shares) || IsShareStructureOpen();
	c->shares = saved;
	return open;
}

/**
 * Test whether a company may receive all shares of another one which it and the issuer do not hold, see
 * #CanReceiveShares.
 * @param holder Receiver of the shares.
 * @param target Company whose shares are received.
 * @return True if the shares can move.
 */
bool CanSqueezeOutShares(CompanyID holder, CompanyID target)
{
	Company *c = Company::GetIfValid(target);
	if (c == nullptr) return false;
	if (holder != target && !CanBecomeShareParent(holder, target)) return false;

	const ShareRegister saved = c->shares;
	const std::vector<ShareHolding> holdings = c->shares.Holdings();
	for (const ShareHolding &h : holdings) {
		if (h.holder != holder && h.holder != target) c->shares.Move(h.holder, holder, h.shares);
	}
	const bool open = IsShareStructureOpen();
	c->shares = saved;
	return open;
}

/**
 * Get the money a company may use to pay for shares or send away. Borrowed money does not count, as with giving money.
 * Otherwise a company could move its loan to another company with a share deal and then let itself go bankrupt.
 * Neither do the dividends it owes by now, see #GetShareUnpaidDividends.
 * @param company The paying company.
 * @return The money, zero when there is none or the company does not exist.
 */
Money GetShareFunds(CompanyID company)
{
	const Company *c = Company::GetIfValid(company);
	if (c == nullptr) return 0;
	return std::max<Money>(c->money - c->current_loan - GetShareUnpaidDividends(c), 0);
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
		if (h.holder != except && h.holder != target->index && h.holder != SHARE_HOLDER_MARKET) return true;
	}
	return false;
}

/** Number of companies removed so far, on this computer only. */
static uint32_t _share_removal_count = 0;

/**
 * Get a number which changes whenever a company is removed. A window which asks for a confirmation compares it, as the
 * number of a removed company may be in use by a new one by then.
 * @return The number.
 */
uint32_t GetShareRemovalCount()
{
	return _share_removal_count;
}

/** Test whether an identifier is used by an offer, a tender offer or a money request. */
static bool IsShareIDUsed(ShareOfferID id)
{
	return std::ranges::find(_share_state.offers, id, &ShareOffer::id) != _share_state.offers.end() ||
			std::ranges::find(_share_state.tenders, id, &ShareTender::id) != _share_state.tenders.end() ||
			std::ranges::find(_share_state.money_requests, id, &ShareMoneyRequest::id) != _share_state.money_requests.end() ||
			std::ranges::find(_share_state.asset_offers, id, &AssetOffer::id) != _share_state.asset_offers.end();
}

/**
 * Get the identifier for the next offer, tender offer or money request. The one after it is then
 * \c _share_state.next_id, once the caller has set that.
 * @return An identifier which is not zero and not in use.
 */
ShareOfferID GetNextShareID()
{
	ShareOfferID id = _share_state.next_id;
	while (id == 0 || IsShareIDUsed(id)) id++;
	return id;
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
		target->share_own_allotted = 0;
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
	/* Shares which leave the company and come back were not agreed to any more. */
	if (from == target->index) target->share_own_allotted = GetShareAllotted(target);
	OnSharesChanged(target, old_parent);
}

/**
 * Issue new shares of a company. Open offers were made for a smaller number of shares, so they end.
 * All checks must have been made before.
 * @param target The company.
 * @param shares Number of new shares.
 * @param holder Who gets them.
 */
void IssueShares(Company *target, uint32_t shares, CompanyID holder)
{
	const CompanyID old_parent = GetParentCompany(target->index);
	[[maybe_unused]] const bool issued = target->shares.Issue(holder, shares);
	assert(issued);
	std::erase_if(_share_state.offers, [&](const ShareOffer &offer) { return offer.target == target->index; });
	std::erase_if(_share_state.tenders, [&](const ShareTender &tender) { return tender.target == target->index; });
	OnSharesChanged(target, old_parent);
}

/** How long a receiver is liable for the debts of the giver: five years. */
static constexpr int32_t ASSET_RECEIPT_DAYS = 5 * 365 + 1;

/** Forget receipts which are older than five years or have been used up. */
void PruneAssetReceipts()
{
	const int32_t today = EconTime::CurDate().base();
	std::erase_if(_share_state.asset_receipts, [&](const AssetReceipt &r) { return r.amount <= 0 || today - r.date > ASSET_RECEIPT_DAYS; });
}

/** Add a receipt to the list. */
static void AddAssetReceipt(const AssetReceipt &receipt)
{
	if (receipt.giver == receipt.receiver || receipt.amount <= 0) return;
	for (AssetReceipt &r : _share_state.asset_receipts) {
		if (r.giver == receipt.giver && r.receiver == receipt.receiver && r.date == receipt.date) {
			r.amount += receipt.amount;
			return;
		}
	}
	_share_state.asset_receipts.push_back(receipt);
}

/**
 * Take an amount off the receipts of \a receiver from \a giver, the oldest first.
 * @return What is left of the amount when the receipts are used up.
 */
static Money UseAssetReceipts(CompanyID giver, CompanyID receiver, Money amount)
{
	while (amount > 0) {
		AssetReceipt *oldest = nullptr;
		for (AssetReceipt &r : _share_state.asset_receipts) {
			if (r.giver != giver || r.receiver != receiver || r.amount <= 0) continue;
			if (oldest == nullptr || r.date < oldest->date) oldest = &r;
		}
		if (oldest == nullptr) break;
		const Money used = std::min(oldest->amount, amount);
		oldest->amount -= used;
		amount -= used;
	}
	return amount;
}

/**
 * Note that a company got property from another one. What goes back to where it came from is no gain any more, so that is
 * taken off first and only the rest is noted.
 * @param giver Where it came from.
 * @param receiver Who got it.
 * @param amount What it got, less what it paid and the loan it took over.
 */
void NoteAssetReceipt(CompanyID giver, CompanyID receiver, Money amount)
{
	PruneAssetReceipts();
	if (giver == receiver || amount <= 0) return;
	amount = UseAssetReceipts(receiver, giver, amount);
	PruneAssetReceipts();
	AddAssetReceipt({giver, receiver, amount, EconTime::CurDate().base()});
}

/** What each company still has from \a giver. */
static std::map<CompanyID, Money> GetAssetReceivers(CompanyID giver)
{
	std::map<CompanyID, Money> receivers;
	for (const AssetReceipt &r : _share_state.asset_receipts) {
		if (r.giver == giver && r.receiver != giver && Company::IsValidID(r.receiver)) receivers[r.receiver] += r.amount;
	}
	return receivers;
}


/**
 * Leave the debt which a bankrupt company leaves behind with those which got property from it in the last five
 * years: each takes over a loan of at most what it got, several of them in proportion to that. Loans stay multiples of
 * #LOAN_INTERVAL, so what is below that stays with the bank.
 * @param c The company which is about to be removed.
 * @param paid What a buyer of it pays.
 */
void PursueBankruptDebt(const Company *c, Money paid)
{
	if (!_settings_game.economy.allow_shares) return;
	PruneAssetReceipts();

	const Money debt = c->current_loan - c->money - paid;
	if (debt <= 0) return;

	const std::map<CompanyID, Money> receivers = GetAssetReceivers(c->index);
	Money total = 0;
	for (const auto &[company, amount] : receivers) total += amount;

	for (const auto &[company, amount] : receivers) {
		Money share = debt >= total ? amount : Money{MulDivShares(static_cast<int64_t>(debt), static_cast<int64_t>(amount), static_cast<int64_t>(total), false)};
		share -= share % LOAN_INTERVAL;
		if (share <= 0) continue;

		Company *receiver = Company::Get(company);
		receiver->current_loan += share;
		UseAssetReceipts(c->index, company, share);
		AddDebtPursuedNews(c, company, share);
		InvalidateCompanyWindows(receiver, true);
	}
}

/**
 * Follow up on the receipts of a company which ceases to exist.
 * @param old_owner The company.
 * @param new_owner The company which takes over all of it without paying, or INVALID_OWNER.
 */
static void RemoveCompanyFromReceipts(CompanyID old_owner, CompanyID new_owner)
{
	PruneAssetReceipts();
	std::vector<AssetReceipt> &receipts = _share_state.asset_receipts;

	if (new_owner != old_owner && Company::IsValidID(new_owner)) {
		for (AssetReceipt &r : receipts) {
			if (r.giver == old_owner) r.giver = new_owner;
			if (r.receiver == old_owner) r.receiver = new_owner;
		}
		std::erase_if(receipts, [](const AssetReceipt &r) { return r.giver == r.receiver; });
		return;
	}

	/* The company cannot be made to pay for what it got any more. Those which got it on from there take its place, or it
	 * would be enough to pass property on and give up the company in the middle. */
	std::map<CompanyID, Money> next = GetAssetReceivers(old_owner);
	std::vector<AssetReceipt> passed;
	for (const AssetReceipt &r : receipts) {
		if (r.receiver != old_owner || r.giver == old_owner) continue;
		Money total = 0;
		for (const auto &[company, amount] : next) total += amount;
		if (total <= 0) break;
		const Money take = std::min(r.amount, total);
		for (auto &[company, amount] : next) {
			const Money part = MulDivShares(static_cast<int64_t>(take), static_cast<int64_t>(amount), static_cast<int64_t>(total), false);
			amount -= part;
			passed.push_back({r.giver, company, part, r.date});
		}
	}
	std::erase_if(receipts, [&](const AssetReceipt &r) { return r.giver == old_owner || r.receiver == old_owner; });
	for (const AssetReceipt &r : passed) AddAssetReceipt(r);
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
	_share_removal_count++;
	ResetSharePropertyDisplay();
	RemoveCompanyFromReceipts(old_owner, new_owner);

	std::erase_if(_share_state.offers, [&](const ShareOffer &offer) {
		return offer.seller == old_owner || offer.buyer == old_owner || offer.target == old_owner;
	});
	std::erase_if(_share_state.tenders, [&](const ShareTender &tender) {
		return tender.offerer == old_owner || tender.target == old_owner;
	});
	std::erase_if(_share_state.money_requests, [&](const ShareMoneyRequest &request) {
		return request.sender == old_owner || request.dest == old_owner;
	});
	std::erase_if(_share_state.asset_offers, [&](const AssetOffer &offer) {
		return offer.seller == old_owner || offer.buyer == old_owner;
	});

	/* The shares of the removed company vanish with it, which also ends its place in any chain of parents. */
	old_company->shares.Reset(old_owner);
	old_company->shares_public = false;

	const bool has_buyer = new_owner != old_owner && Company::IsValidID(new_owner);
	for (Company *c : Company::Iterate()) {
		if (c->index == old_owner) continue;
		const uint32_t shares = c->shares.Get(old_owner);
		if (shares == 0) continue;
		const CompanyID to = has_buyer && CanReceiveShares(new_owner, old_owner, c->index, shares) ? new_owner : SHARE_HOLDER_MARKET;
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
			if (owner != c->index && Company::IsValidID(owner) && CanReceiveShares(owner, c->index, c->index, SHARES_PER_LEGACY_SLOT)) {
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

	/* Companies which hold all of each other's shares get their own shares back, until there are none. */
	for (;;) {
		const std::array<bool, MAX_COMPANIES> open = GetShareOpenCompanies();
		auto it = std::ranges::find(open, false);
		if (it == open.end()) break;
		Company *c = Company::Get(static_cast<CompanyID>(it - open.begin()));
		Debug(sl, 0, "All shares of company {} are held in a circle, returning them to it", c->index + 1);
		c->shares.Reset(c->index);
	}

	for (Company *c : Company::Iterate()) {
		c->share_own_allotted = GetParentCompany(c->index) == CompanyID::Invalid() ? 0 : GetShareAllotted(c);
	}

	/* Offers and requests are answered by their identifier, so each needs one of its own. */
	std::vector<ShareOfferID> seen{0};
	auto repeated = [&seen](const auto &entry) {
		if (std::ranges::find(seen, entry.id) != seen.end()) return true;
		seen.push_back(entry.id);
		return false;
	};
	std::erase_if(_share_state.offers, repeated);
	std::erase_if(_share_state.tenders, repeated);
	std::erase_if(_share_state.money_requests, repeated);
	std::erase_if(_share_state.asset_offers, repeated);

	std::erase_if(_share_state.asset_offers, [](const AssetOffer &offer) {
		return !Company::IsValidID(offer.seller) || !Company::IsValidID(offer.buyer) || offer.seller == offer.buyer || offer.price < 0 || offer.debt < 0;
	});
	std::erase_if(_share_state.asset_receipts, [](const AssetReceipt &r) {
		return !Company::IsValidID(r.giver) || !Company::IsValidID(r.receiver) || r.giver == r.receiver || r.amount <= 0;
	});
	std::erase_if(_share_state.agreements, [](const InfraAgreement &a) {
		return !Company::IsValidID(a.first) || !Company::IsValidID(a.second) || a.first == a.second;
	});
	RebuildInfraAgreements();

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
		/* Only other companies which hold shares of the sender agree, each one once. */
		std::vector<CompanyID> approved;
		for (CompanyID holder : request.approved) {
			if (!Company::IsValidID(holder) || holder == request.sender || Company::Get(request.sender)->shares.Get(holder) == 0) continue;
			if (std::ranges::find(approved, holder) == approved.end()) approved.push_back(holder);
		}
		request.approved = std::move(approved);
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
