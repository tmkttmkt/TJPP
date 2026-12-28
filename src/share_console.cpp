/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file share_console.cpp The 'share' console command. */

#include "stdafx.h"
#include "command_func.h"
#include "company_base.h"
#include "company_func.h"
#include "console_func.h"
#include "core/backup_type.hpp"
#include "core/string_consumer.hpp"
#include "economy_func.h"
#include "network/network.h"
#include "share_base.h"
#include "share_cmd.h"
#include "share_func.h"
#include "strings_func.h"
#include "town.h"

#include "table/strings.h"

#include "safeguards.h"

static void PrintShareError(const CommandCost &result)
{
	const StringID message = result.GetErrorMessage();
	if (message == STR_ERROR_NOT_ENOUGH_CASH_REQUIRES_CURRENCY) {
		IConsolePrint(CC_ERROR, "share: failed: not enough money.");
	} else if (message == INVALID_STRING_ID) {
		IConsolePrint(CC_ERROR, "share: failed: not possible (are shares enabled, and are all company numbers valid?).");
	} else {
		IConsolePrint(CC_ERROR, "share: failed: {}", GetString(message));
	}
}

/** Report the result of a share command once it has been executed. */
void CcShareConsole(const CommandCost &result, Commands, TileIndex, const CommandPayloadBase &, CallbackParameter)
{
	if (result.Failed()) {
		PrintShareError(result);
	} else {
		IConsolePrint(CC_INFO, "share: done (amount: {}).", static_cast<int64_t>(result.GetCost()));
	}
}

/**
 * Test a share command as the given company, and send it when the test succeeds.
 * @param actor Company the command acts for.
 * @param args Command parameters.
 */
template <Commands Tcmd, typename... Targs>
static void RunShareCommand(CompanyID actor, Targs... args)
{
	AutoRestoreBackup cur_company(_current_company, actor);
	if (actor == _local_company) {
		const StringID refusal = GetShareCommandRefusal(Tcmd);
		if (refusal != STR_NULL) {
			IConsolePrint(CC_ERROR, "share: failed: {}", GetString(refusal));
			return;
		}
	}
	const CommandCost test = Command<Tcmd>::Do({}, args...);
	if (test.Failed()) {
		PrintShareError(test);
		return;
	}
	if (!Command<Tcmd>::Post(CommandCallback::ShareConsole, args...)) {
		IConsolePrint(CC_ERROR, "share: the command could not be sent.");
	}
}

static std::string CompanyLabel(CompanyID company)
{
	if (company == SHARE_HOLDER_MARKET) return "market";
	if (!Company::IsValidID(company)) return "-";
	return fmt::format("#{} {}", company.base() + 1, GetString(STR_COMPANY_NAME, company));
}

/** Parse a company number as shown to the user, which starts at 1. */
static std::optional<CompanyID> ParseShareCompany(std::string_view arg)
{
	auto number = ParseInteger<uint>(arg, 10);
	if (number.has_value() && *number >= 1 && *number <= MAX_COMPANIES) {
		const CompanyID company(*number - 1);
		if (Company::IsValidID(company)) return company;
	}
	IConsolePrint(CC_ERROR, "share: '{}' is not an existing company number.", arg);
	return std::nullopt;
}

template <typename T>
static std::optional<T> ParseShareNumber(std::string_view arg, const char *what, T max = std::numeric_limits<T>::max())
{
	auto number = ParseInteger<uint64_t>(arg, 10);
	if (number.has_value() && *number <= static_cast<uint64_t>(max)) return static_cast<T>(*number);
	IConsolePrint(CC_ERROR, "share: '{}' is not a valid {}.", arg, what);
	return std::nullopt;
}

static std::optional<Money> ParseShareMoney(std::string_view arg)
{
	auto number = ParseShareNumber<int64_t>(arg, "amount of money");
	if (!number.has_value()) return std::nullopt;
	return Money{*number};
}

/** A paid dividend rate as a percentage with two decimals. */
static std::string DividendText(uint32_t paid)
{
	return fmt::format("{}.{:02}%", paid / SHARE_DIVIDEND_UNITS, paid % SHARE_DIVIDEND_UNITS / (SHARE_DIVIDEND_UNITS / 100));
}

static void PrintShareRegister(const Company *c)
{
	const uint32_t issued = c->shares.Issued();
	/* The target of the dividend rate tells where the price is going, so only the company itself sees it. */
	const std::string target = c->index == _local_company ? fmt::format("target: {}%, ", c->dividend_rate) : std::string{};
	IConsolePrint(CC_INFO, "{}: {}, parent: {}, {} shares issued, dividend {}paid: {}", CompanyLabel(c->index),
			c->shares_public ? "public" : "private", CompanyLabel(GetParentCompany(c->index)), issued, target, DividendText(c->dividend_paid));
	for (const ShareHolding &h : c->shares.Holdings()) {
		const uint64_t part = uint64_t{h.shares} * 10000 / issued;
		IConsolePrint(CC_DEFAULT, "    {}: {} shares ({}.{:02}%)", CompanyLabel(h.holder), h.shares, part / 100, part % 100);
	}
}

static void PrintShareMoneyRequests()
{
	for (const ShareMoneyRequest &r : _share_state.money_requests) {
		const Company *sender = Company::GetIfValid(r.sender);
		if (sender == nullptr) continue;
		const uint64_t part = GetShareMoneyVotes(r) * 10 / sender->shares.Issued();
		IConsolePrint(CC_INFO, "money request {}: {} wants to send {} to {}, {}.{:02}% of the shares in favour (two thirds needed)",
				r.id, CompanyLabel(r.sender), static_cast<int64_t>(r.amount), CompanyLabel(r.dest), part / 100, part % 100);
	}
}

static void PrintShareOffers()
{
	if (_share_state.offers.empty()) IConsolePrint(CC_DEFAULT, "No open offers.");
	for (const ShareOffer &o : _share_state.offers) {
		const bool needs_approval = o.target != o.seller && o.target != o.buyer && !Company::Get(o.target)->shares_public;
		IConsolePrint(CC_INFO, "offer {}: {} sells {} shares of {} to {} for {}{}", o.id, CompanyLabel(o.seller), o.shares,
				CompanyLabel(o.target), CompanyLabel(o.buyer), static_cast<int64_t>(o.price),
				!needs_approval ? "" : (o.approved ? " (approved)" : " (waiting for approval of the issuing company)"));
	}
}

static void PrintShareTenders()
{
	for (const ShareTender &t : _share_state.tenders) {
		IConsolePrint(CC_INFO, "tender {}: {} buys shares of {} at {} per share, {} month(s) left{}", t.id, CompanyLabel(t.offerer),
				CompanyLabel(t.target), static_cast<int64_t>(t.price), t.months_left, t.go_private ? ", to take it private" : "");
	}
}

static void PrintShareMarket()
{
	IConsolePrint(CC_INFO, "Market funds: {}, monthly inflow: {}", static_cast<int64_t>(_share_state.market_cash),
			static_cast<int64_t>(ShareMarketInflow(GetWorldPopulation(), _economy.inflation_prices)));
	for (const Company *c : Company::Iterate()) {
		if (!c->shares_public && c->shares.Get(SHARE_HOLDER_MARKET) == 0) continue;
		const uint32_t held = c->shares.Get(SHARE_HOLDER_MARKET);
		const uint32_t issued = c->shares.Issued();
		const uint32_t block = std::max<uint32_t>(issued / 100, 1);
		const uint32_t buyable = std::min(held, block);
		const uint32_t room = c->shares_public ? GetShareIntakeRoom(c) : GetShareIntakeRoom(c, SHARE_LISTING_DIVIDEND * SHARE_DIVIDEND_UNITS);
		const uint32_t sellable = std::min({issued - held, block, room});
		IConsolePrint(CC_DEFAULT, "    {}{}: valuation {}, {} of {} shares on the market, buy {} shares for {}, sell {} shares for {}, takes {} more this month",
				CompanyLabel(c->index), c->shares_public ? "" : " (private, only the company itself can buy them back)",
				static_cast<int64_t>(GetShareValuation(c)), held, issued,
				buyable, static_cast<int64_t>(GetShareBuyCost(c, buyable)),
				sellable, static_cast<int64_t>(GetShareSaleProceeds(c, _local_company, sellable)), room);
	}
}

static void PrintShareQuote(const Company *c, uint32_t shares)
{
	const uint32_t held = c->shares.Get(SHARE_HOLDER_MARKET);
	const uint32_t issued = c->shares.Issued();
	const char *state = c->shares_public ? "public" : (held == 0 ? "private (prices if it went public)" : "private (only the company itself can buy)");
	IConsolePrint(CC_INFO, "{}: {}, valuation {}, expected yearly profit {}", CompanyLabel(c->index), state,
			static_cast<int64_t>(GetShareValuation(c)), static_cast<int64_t>(GetShareExpectedProfit(c)));
	if (shares <= held) {
		IConsolePrint(CC_DEFAULT, "    buying {} shares costs {}", shares, static_cast<int64_t>(GetShareBuyCost(c, shares)));
		const std::optional<Money> own = GetShareBuyTotal(c, c->index, shares);
		if (own.has_value() && *own != GetShareBuyCost(c, shares)) {
			IConsolePrint(CC_DEFAULT, "    the company itself pays {} with the part of the market", static_cast<int64_t>(*own));
		}
	} else {
		IConsolePrint(CC_DEFAULT, "    the market only has {} shares to sell", held);
	}
	const uint32_t room = c->shares_public ? GetShareIntakeRoom(c) : GetShareIntakeRoom(c, SHARE_LISTING_DIVIDEND * SHARE_DIVIDEND_UNITS);
	IConsolePrint(CC_DEFAULT, "    the market takes {} more shares this month, sales and new shares together", room);
	if (shares <= issued - held && shares <= room) {
		IConsolePrint(CC_DEFAULT, "    selling {} shares pays {}", shares, static_cast<int64_t>(GetShareSaleProceeds(c, _local_company, shares)));
	}
	if (uint64_t{issued} + shares <= SHARES_MAX_ISSUED && shares <= room) {
		IConsolePrint(CC_DEFAULT, "    issuing {} new shares pays {}", shares, static_cast<int64_t>(GetShareIssueProceeds(c, shares)));
	}
	IConsolePrint(CC_DEFAULT, "    lowest price per share to take it private: {}", static_cast<int64_t>(GetShareMinimumPrivatisationPrice(c, held)));
}

static void PrintShareHelp()
{
	IConsolePrint(CC_HELP, "Trade company shares. A company starts with {} shares. Amounts are in the base currency.", SHARES_INITIAL);
	IConsolePrint(CC_HELP, "  share list [company]                          - who holds which shares");
	IConsolePrint(CC_HELP, "  share offers                                  - open offers, tender offers and money requests");
	IConsolePrint(CC_HELP, "  share market | share quote <company> <shares> - stock market and prices");
	IConsolePrint(CC_HELP, "  share offer <to> <company> <shares> <price>   - offer your shares, <price> is the total");
	IConsolePrint(CC_HELP, "  share approve <offer>                         - issuing company of a private company agrees");
	IConsolePrint(CC_HELP, "  share accept|reject|cancel <offer>");
	IConsolePrint(CC_HELP, "  share publish <shares> [min-total]            - go public by selling own shares (0 if the market has some)");
	IConsolePrint(CC_HELP, "  share buy|sell <company> <shares> [limit]     - trade with the stock market, limit is a total");
	IConsolePrint(CC_HELP, "  share issue <shares> [min-total]              - issue new shares to the market");
	IConsolePrint(CC_HELP, "  share issue_approve <company> <shares>        - allow a subsidiary to issue new shares");
	IConsolePrint(CC_HELP, "  share tender <company> <price-per-share> [private]");
	IConsolePrint(CC_HELP, "  share tender_accept <tender> [shares] | share tender_withdraw <tender>");
	IConsolePrint(CC_HELP, "  share dividend <percent>                      - target part of the quarterly profit for the others");
	IConsolePrint(CC_HELP, "  share money <company> <amount>                - ask your shareholders to agree to sending money, 0 withdraws");
	IConsolePrint(CC_HELP, "  share money_approve <request>                 - agree as shareholder, two thirds are needed");
	IConsolePrint(CC_HELP, "  share found <capital>                         - new company of which you hold every share");
	IConsolePrint(CC_HELP, "  share evict <company>                         - remove the players of a wholly owned subsidiary");
	IConsolePrint(CC_HELP, "Borrowed money cannot pay for shares. With economy.give_money off, companies cannot trade with each other.");
	IConsolePrint(CC_HELP, "The console of a dedicated server can act for any company by putting 'as <company>' after 'share'.");
}

/** The 'share' console command. @copydoc IConsoleCmdProc */
bool ConShare(std::span<std::string_view> argv)
{
	if (argv.empty() || argv.size() < 2) {
		PrintShareHelp();
		return true;
	}

	if (_game_mode != GameMode::Normal) {
		IConsolePrint(CC_ERROR, "share: there is no running game.");
		return true;
	}

	std::span<std::string_view> args = argv.subspan(1);
	std::optional<CompanyID> as_company;
	if (args.size() >= 2 && args[0] == "as") {
		as_company = ParseShareCompany(args[1]);
		if (!as_company.has_value()) return true;
		args = args.subspan(2);
	}
	if (args.empty()) {
		PrintShareHelp();
		return true;
	}

	const std::string_view action = args[0];
	args = args.subspan(1);

	/* Commands which only show information. */
	if (action == "help") {
		PrintShareHelp();
		return true;
	}
	if (action == "list") {
		if (args.empty()) {
			for (const Company *c : Company::Iterate()) PrintShareRegister(c);
		} else {
			auto company = ParseShareCompany(args[0]);
			if (company.has_value()) PrintShareRegister(Company::Get(*company));
		}
		return true;
	}
	if (action == "offers") {
		PrintShareOffers();
		PrintShareTenders();
		PrintShareMoneyRequests();
		return true;
	}
	if (action == "market") {
		PrintShareMarket();
		return true;
	}
	if (action == "quote" && args.size() == 2) {
		auto company = ParseShareCompany(args[0]);
		if (!company.has_value()) return true;
		auto shares = ParseShareNumber<uint32_t>(args[1], "number of shares", SHARES_MAX_ISSUED);
		if (shares.has_value()) PrintShareQuote(Company::Get(*company), *shares);
		return true;
	}

	if (!_settings_game.economy.allow_shares) {
		IConsolePrint(CC_ERROR, "share: shares are disabled (setting economy.allow_shares).");
		return true;
	}

	CompanyID actor = _local_company;
	if (as_company.has_value()) {
		/* A host who plays a company himself must not move the property of other players. */
		if (*as_company != _local_company && !_network_dedicated) {
			IConsolePrint(CC_ERROR, "share: only the console of a dedicated server can act for another company.");
			return true;
		}
		actor = *as_company;
	}
	if (!Company::IsValidID(actor)) {
		IConsolePrint(CC_ERROR, "share: you have no company, use 'share as <company> ...'.");
		return true;
	}

	if (action == "offer" && args.size() == 4) {
		auto buyer = ParseShareCompany(args[0]);
		if (!buyer.has_value()) return true;
		auto target = ParseShareCompany(args[1]);
		if (!target.has_value()) return true;
		auto shares = ParseShareNumber<uint32_t>(args[2], "number of shares", SHARES_MAX_ISSUED);
		if (!shares.has_value()) return true;
		auto price = ParseShareMoney(args[3]);
		if (!price.has_value()) return true;
		RunShareCommand<Commands::ShareOfferCreate>(actor, *buyer, *target, *shares, *price);
		return true;
	}

	static constexpr std::pair<std::string_view, ShareOfferAction> offer_actions[] = {
		{"accept", ShareOfferAction::Accept}, {"reject", ShareOfferAction::Reject},
		{"cancel", ShareOfferAction::Cancel}, {"approve", ShareOfferAction::Approve},
	};
	for (const auto &[name, offer_action] : offer_actions) {
		if (action != name || args.size() != 1) continue;
		auto id = ParseShareNumber<ShareOfferID>(args[0], "offer number");
		if (id.has_value()) RunShareCommand<Commands::ShareOfferRespond>(actor, *id, offer_action, Money{INT64_MAX});
		return true;
	}

	if (action == "publish" && (args.size() == 1 || args.size() == 2)) {
		auto shares = ParseShareNumber<uint32_t>(args[0], "number of shares", SHARES_MAX_ISSUED);
		if (!shares.has_value()) return true;
		auto limit = args.size() == 2 ? ParseShareMoney(args[1]) : std::optional<Money>{Money{0}};
		if (limit.has_value()) RunShareCommand<Commands::SharePublish>(actor, *shares, *limit);
		return true;
	}

	if ((action == "buy" || action == "sell") && (args.size() == 2 || args.size() == 3)) {
		const bool buy = action == "buy";
		auto target = ParseShareCompany(args[0]);
		if (!target.has_value()) return true;
		auto shares = ParseShareNumber<uint32_t>(args[1], "number of shares", SHARES_MAX_ISSUED);
		if (!shares.has_value()) return true;
		auto limit = args.size() == 3 ? ParseShareMoney(args[2]) : std::optional<Money>{Money{buy ? INT64_MAX : 0}};
		if (limit.has_value()) RunShareCommand<Commands::ShareMarketTrade>(actor, *target, buy, *shares, *limit);
		return true;
	}

	if (action == "tender" && (args.size() == 2 || (args.size() == 3 && args[2] == "private"))) {
		auto target = ParseShareCompany(args[0]);
		if (!target.has_value()) return true;
		auto price = ParseShareMoney(args[1]);
		if (price.has_value()) RunShareCommand<Commands::ShareTenderCreate>(actor, *target, *price, args.size() == 3);
		return true;
	}

	if ((action == "tender_accept" && (args.size() == 1 || args.size() == 2)) || (action == "tender_withdraw" && args.size() == 1)) {
		auto id = ParseShareNumber<ShareOfferID>(args[0], "tender number");
		if (!id.has_value()) return true;
		auto shares = args.size() == 2 ? ParseShareNumber<uint32_t>(args[1], "number of shares", SHARES_MAX_ISSUED) : std::optional<uint32_t>{0};
		if (!shares.has_value()) return true;
		const ShareTenderAction tender_action = action == "tender_accept" ? ShareTenderAction::Accept : ShareTenderAction::Withdraw;
		RunShareCommand<Commands::ShareTenderRespond>(actor, *id, tender_action, *shares);
		return true;
	}

	if (action == "issue" && (args.size() == 1 || args.size() == 2)) {
		auto shares = ParseShareNumber<uint32_t>(args[0], "number of shares", SHARES_MAX_ISSUED);
		if (!shares.has_value()) return true;
		auto limit = args.size() == 2 ? ParseShareMoney(args[1]) : std::optional<Money>{Money{0}};
		if (limit.has_value()) RunShareCommand<Commands::ShareIssue>(actor, *shares, *limit);
		return true;
	}

	if (action == "issue_approve" && args.size() == 2) {
		auto target = ParseShareCompany(args[0]);
		if (!target.has_value()) return true;
		auto shares = ParseShareNumber<uint32_t>(args[1], "number of shares", SHARES_MAX_ISSUED);
		if (shares.has_value()) RunShareCommand<Commands::ShareIssueApprove>(actor, *target, *shares);
		return true;
	}

	if (action == "money" && args.size() == 2) {
		auto dest = ParseShareCompany(args[0]);
		if (!dest.has_value()) return true;
		auto amount = ParseShareMoney(args[1]);
		if (!amount.has_value()) return true;
		if (actor == _local_company && IsShareParentPlayer(GetShareHome(), actor)) {
			RunShareCommand<Commands::ShareMoneyRequestAsParent>(actor, *dest, *amount);
		} else {
			RunShareCommand<Commands::ShareMoneyRequest>(actor, *dest, *amount);
		}
		return true;
	}

	if (action == "money_approve" && args.size() == 1) {
		auto id = ParseShareNumber<ShareOfferID>(args[0], "request number");
		if (id.has_value()) RunShareCommand<Commands::ShareMoneyApprove>(actor, *id);
		return true;
	}

	if (action == "dividend" && args.size() == 1) {
		auto percent = ParseShareNumber<uint8_t>(args[0], "percentage", 100);
		if (percent.has_value()) RunShareCommand<Commands::ShareSetDividend>(actor, *percent);
		return true;
	}

	if (action == "found" && args.size() == 1) {
		auto capital = ParseShareMoney(args[0]);
		if (capital.has_value()) RunShareCommand<Commands::ShareFoundSubsidiary>(actor, *capital);
		return true;
	}

	if (action == "evict" && args.size() == 1) {
		auto target = ParseShareCompany(args[0]);
		if (target.has_value()) RunShareCommand<Commands::ShareEvict>(actor, *target);
		return true;
	}

	IConsolePrint(CC_ERROR, "share: unknown subcommand or wrong number of arguments, see 'share help'.");
	return true;
}
