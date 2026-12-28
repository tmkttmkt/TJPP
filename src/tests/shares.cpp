/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 */

/** @file shares.cpp Tests for company shares. */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "../command_func.h"
#include "../company_base.h"
#include "../company_cmd.h"
#include "../company_func.h"
#include "../core/backup_type.hpp"
#include "../map_func.h"
#include "../misc_cmd.h"
#include "../share_base.h"
#include "../share_cmd.h"
#include "../share_func.h"
#include "../economy_func.h"
#include "../core/random_func.hpp"
#include "../station_base.h"
#include "../ship.h"

#include "table/strings.h"

#include "../safeguards.h"

namespace {

/** A few companies with plenty of money, and share trading enabled. */
struct ShareTestCompanies {
	AutoRestoreBackup<EconomySettings> economy{_settings_game.economy, _settings_game.economy};
	AutoRestoreBackup<CompanyID> current{_current_company, CompanyID(0)};
	std::vector<Company *> companies;

	ShareTestCompanies(uint count)
	{
		_settings_game.economy.allow_shares = true;
		_settings_game.economy.give_money = true;
		_settings_game.difficulty.infinite_money = false;
		InitializeShares();
		for (uint i = 0; i < count; i++) {
			Company *c = Company::CreateAtIndex(CompanyID(i));
			c->money = 1000000;
			this->companies.push_back(c);
		}
	}

	~ShareTestCompanies()
	{
		_company_pool.CleanPool();
		InitializeShares();
	}

	Company *operator[](uint i) { return this->companies[i]; }

	Money TotalMoney() const
	{
		Money total = 0;
		for (const Company *c : Company::Iterate()) total += c->money;
		return total;
	}

	void CheckTotals() const
	{
		for (const Company *c : Company::Iterate()) CHECK(c->shares.Total() >= SHARES_INITIAL);
	}
};

template <Commands Tcmd, typename... Targs>
CommandCost RunAs(uint company, Targs... args)
{
	_current_company = CompanyID(company);
	return Command<Tcmd>::Do(DoCommandFlag::Execute, args...);
}

/** Offer shares and accept the offer. */
CommandCost Trade(uint seller, uint buyer, uint target, uint32_t shares, Money price)
{
	CommandCost res = RunAs<Commands::ShareOfferCreate>(seller, CompanyID(buyer), CompanyID(target), shares, price);
	if (res.Failed()) return res;
	const ShareOfferID id = _share_state.offers.back().id;
	if (target != seller && target != buyer) RunAs<Commands::ShareOfferRespond>(target, id, ShareOfferAction::Approve);
	return RunAs<Commands::ShareOfferRespond>(buyer, id, ShareOfferAction::Accept);
}

/** Buy or sell without a price limit. */
CommandCost MarketTrade(uint actor, uint target, bool buy, uint32_t shares)
{
	return RunAs<Commands::ShareMarketTrade>(actor, CompanyID(target), buy, shares, Money{buy ? INT64_MAX : 0});
}

} // namespace

TEST_CASE("Shares - register keeps the total", "[shares]")
{
	ShareRegister reg;
	reg.Reset(CompanyID(3));
	CHECK(reg.Total() == SHARES_INITIAL);
	CHECK(reg.Move(CompanyID(3), CompanyID(7), 4000));
	CHECK(reg.Move(CompanyID(3), CompanyID(1), 1000));
	CHECK(reg.Move(CompanyID(7), SHARE_HOLDER_MARKET, 500));
	CHECK_FALSE(reg.Move(CompanyID(1), CompanyID(7), 1001));
	CHECK(reg.Move(CompanyID(1), CompanyID(1), 1000));
	CHECK(reg.Total() == SHARES_INITIAL);
	CHECK(reg.Get(CompanyID(1)) == 1000);
	CHECK(reg.Get(CompanyID(3)) == 5000);
	CHECK(reg.Get(CompanyID(7)) == 3500);
	CHECK(reg.Get(SHARE_HOLDER_MARKET) == 500);
	CHECK(std::ranges::is_sorted(reg.Holdings(), {}, [](const ShareHolding &h) { return h.holder.base(); }));
	CHECK(reg.Move(CompanyID(1), CompanyID(3), 1000));
	CHECK(reg.Get(CompanyID(1)) == 0);
	CHECK(reg.Holdings().size() == 3);
}

TEST_CASE("Shares - offers move shares and money only between the parties", "[shares]")
{
	ShareTestCompanies t(3);
	const Money total = t.TotalMoney();

	CHECK(t[0]->shares.Get(t[0]->index) == SHARES_INITIAL);
	CHECK(RunAs<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(0), uint32_t{3000}, Money{5000}).Succeeded());
	const ShareOfferID id = _share_state.offers.back().id;
	CHECK(t[0]->shares.Get(t[1]->index) == 0);

	/* Only the buyer may accept. */
	CHECK(RunAs<Commands::ShareOfferRespond>(2, id, ShareOfferAction::Accept).Failed());
	CHECK(RunAs<Commands::ShareOfferRespond>(1, id, ShareOfferAction::Accept).Succeeded());
	CHECK(t[0]->shares.Get(t[1]->index) == 3000);
	CHECK(t[0]->money == 1005000);
	CHECK(t[1]->money == 995000);
	CHECK(t.TotalMoney() == total);
	CHECK(_share_state.offers.empty());

	/* A private company has to approve transfers it takes no part in. */
	CHECK(RunAs<Commands::ShareOfferCreate>(1, CompanyID(2), CompanyID(0), uint32_t{1000}, Money{100}).Succeeded());
	const ShareOfferID second = _share_state.offers.back().id;
	CommandCost res = RunAs<Commands::ShareOfferRespond>(2, second, ShareOfferAction::Accept);
	CHECK(res.GetErrorMessage() == STR_ERROR_SHARES_NEED_APPROVAL);
	CHECK(RunAs<Commands::ShareOfferRespond>(1, second, ShareOfferAction::Approve).Failed());
	CHECK(RunAs<Commands::ShareOfferRespond>(0, second, ShareOfferAction::Approve).Succeeded());
	CHECK(RunAs<Commands::ShareOfferRespond>(2, second, ShareOfferAction::Accept).Succeeded());
	CHECK(t[0]->shares.Get(t[2]->index) == 1000);
	CHECK(t[0]->money == 1005000);
	CHECK(t.TotalMoney() == total);
	t.CheckTotals();
}

TEST_CASE("Shares - offers are checked again when accepted", "[shares]")
{
	ShareTestCompanies t(3);

	CHECK(RunAs<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(0), uint32_t{10000}, Money{10}).Succeeded());
	const ShareOfferID first = _share_state.offers.back().id;
	CHECK(Trade(0, 2, 0, 1, 0).Succeeded());
	CHECK(RunAs<Commands::ShareOfferRespond>(1, first, ShareOfferAction::Accept).GetErrorMessage() == STR_ERROR_SHARES_NOT_ENOUGH);

	CHECK(RunAs<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(0), uint32_t{100}, Money{2000000}).Succeeded());
	const ShareOfferID expensive = _share_state.offers.back().id;
	CHECK(RunAs<Commands::ShareOfferRespond>(1, expensive, ShareOfferAction::Accept).Failed());
	CHECK(t[1]->money == 1000000);
	CHECK(t[0]->shares.Get(t[1]->index) == 0);

	/* Rejecting and withdrawing. */
	CHECK(RunAs<Commands::ShareOfferRespond>(2, expensive, ShareOfferAction::Cancel).Failed());
	CHECK(RunAs<Commands::ShareOfferRespond>(1, expensive, ShareOfferAction::Reject).Succeeded());
	CHECK(RunAs<Commands::ShareOfferRespond>(0, first, ShareOfferAction::Cancel).Succeeded());
	CHECK(_share_state.offers.empty());

	/* Nobody can offer shares which are not theirs, and nothing works without the setting. */
	CHECK(RunAs<Commands::ShareOfferCreate>(1, CompanyID(2), CompanyID(0), uint32_t{1}, Money{0}).Failed());
	_settings_game.economy.allow_shares = false;
	CHECK(RunAs<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(0), uint32_t{1}, Money{0}).Failed());
}

TEST_CASE("Shares - majorities make parents and cycles are refused", "[shares]")
{
	ShareTestCompanies t(4);

	CHECK(Trade(0, 1, 0, 5000, 0).Succeeded());
	CHECK(GetParentCompany(t[0]->index) == CompanyID::Invalid());
	CHECK(Trade(0, 1, 0, 1, 0).Succeeded());
	CHECK(GetParentCompany(t[0]->index) == t[1]->index);

	/* Owning every share does not merge the companies. */
	CHECK(Trade(0, 1, 0, 4999, 0).Succeeded());
	CHECK(Company::IsValidID(CompanyID(0)));
	CHECK(t[0]->shares.Get(t[1]->index) == SHARES_INITIAL);

	/* 1 owns 0, 2 owns 1: neither 0 nor 1 may own 2. */
	CHECK(Trade(1, 2, 1, 6000, 0).Succeeded());
	CHECK(Trade(2, 0, 2, 5000, 0).Succeeded());
	CHECK(Trade(2, 0, 2, 1, 0).GetErrorMessage() == STR_ERROR_SHARES_PARENT_CYCLE);
	CHECK(GetParentCompany(t[2]->index) == CompanyID::Invalid());

	/* A company with other owners may not give shares away which are worth something, so make these worth nothing. */
	/* The value includes the money of the companies it holds. */
	t[0]->money = 0;
	t[1]->money = 0;
	t[2]->money = 0;
	/* Shares bought from other holders count the same way. */
	CHECK(Trade(2, 1, 2, 5000, 0).Succeeded());
	CHECK(Trade(0, 1, 2, 1, 0).GetErrorMessage() == STR_ERROR_SHARES_PARENT_CYCLE);
	CHECK(Trade(1, 0, 2, 1, 0).GetErrorMessage() == STR_ERROR_SHARES_PARENT_CYCLE);

	/* An unrelated company may take the majority. */
	CHECK(Trade(1, 3, 2, 5000, 0).Succeeded());
	CHECK(Trade(0, 3, 2, 1, 0).Succeeded());
	CHECK(GetParentCompany(t[2]->index) == t[3]->index);
	t.CheckTotals();
}

TEST_CASE("Shares - conversion from and to 25% slots", "[shares]")
{
	ShareTestCompanies t(3);

	t[0]->share_owners = {CompanyID(1), INVALID_OWNER, CompanyID(1), CompanyID(2)};
	t[1]->share_owners = {CompanyID(0), CompanyID(0), CompanyID(0), INVALID_OWNER};
	/* Owners which do not exist are dropped. */
	t[2]->share_owners = {CompanyID(100), INVALID_OWNER, INVALID_OWNER, INVALID_OWNER};
	ConvertLegacyShares();
	t.CheckTotals();
	CHECK(t[0]->shares.Get(t[0]->index) == 2500);
	CHECK(t[0]->shares.Get(t[1]->index) == 5000);
	CHECK(t[0]->shares.Get(t[2]->index) == 2500);
	/* 0 is not yet a child of 1, so 1 can give away 75%: 0 then is the parent of 1. */
	CHECK(t[1]->shares.Get(t[0]->index) == 7500);
	CHECK(t[2]->shares.Get(t[2]->index) == 10000);
	for (const Company *c : Company::Iterate()) {
		for (CompanyID owner : c->share_owners) CHECK(owner == INVALID_OWNER);
	}

	/* Two majorities in both directions are reduced to one. */
	t[0]->share_owners = {CompanyID(1), CompanyID(1), CompanyID(1), INVALID_OWNER};
	t[1]->share_owners = {CompanyID(0), CompanyID(0), CompanyID(0), INVALID_OWNER};
	ConvertLegacyShares();
	CHECK(t[0]->shares.Get(t[1]->index) == 7500);
	CHECK(t[1]->shares.Get(t[0]->index) == 5000);
	CHECK(GetParentCompany(t[1]->index) == CompanyID::Invalid());

	/* Rounding down to 25% steps. */
	t[2]->shares.Move(t[2]->index, t[0]->index, 7499);
	t[2]->shares.Move(t[2]->index, t[1]->index, 2501);
	auto slots = GetLegacyShareOwners(t[2]);
	CHECK(std::ranges::count(slots, t[0]->index) == 2);
	CHECK(std::ranges::count(slots, t[1]->index) == 1);
	CHECK(std::ranges::count(slots, INVALID_OWNER) == 1);
}

TEST_CASE("Shares - removing a company", "[shares]")
{
	ShareTestCompanies t(4);
	CHECK(Trade(1, 0, 1, 3000, 0).Succeeded());
	CHECK(Trade(0, 2, 0, 4000, 0).Succeeded());
	CHECK(RunAs<Commands::ShareOfferCreate>(1, CompanyID(0), CompanyID(1), uint32_t{100}, Money{1}).Succeeded());
	CHECK(RunAs<Commands::ShareOfferCreate>(1, CompanyID(3), CompanyID(1), uint32_t{100}, Money{1}).Succeeded());
	const Money total = t.TotalMoney();

	SECTION("without a buyer the shares go to the market") {
		RemoveCompanyFromShares(t[0]->index, INVALID_OWNER);
		CHECK(t[1]->shares.Get(SHARE_HOLDER_MARKET) == 3000);
		CHECK(t[1]->shares.Get(t[1]->index) == 7000);
		CHECK(t[0]->shares.Get(t[0]->index) == SHARES_INITIAL);
	}
	SECTION("with a buyer the holdings go to the buyer") {
		RemoveCompanyFromShares(t[0]->index, t[3]->index);
		CHECK(t[1]->shares.Get(t[3]->index) == 3000);
		CHECK(t[1]->shares.Get(t[1]->index) == 7000);
		CHECK(t[0]->shares.Get(t[0]->index) == SHARES_INITIAL);
	}

	CHECK(t[1]->shares.Get(t[0]->index) == 0);
	CHECK(_share_state.offers.size() == 1);
	CHECK(t.TotalMoney() == total);
	t.CheckTotals();
}

TEST_CASE("Shares - taking over holdings never creates a parent cycle", "[shares]")
{
	ShareTestCompanies t(3);
	/* 2 is the parent of 0, and 1 is the parent of 2. */
	CHECK(Trade(0, 2, 0, 6000, 0).Succeeded());
	CHECK(Trade(2, 1, 2, 6000, 0).Succeeded());

	/* 0 takes over 1, which would make 0 and 2 parents of each other. */
	RemoveCompanyFromShares(t[1]->index, t[0]->index);
	CHECK(t[2]->shares.Get(SHARE_HOLDER_MARKET) == 6000);
	CHECK(GetParentCompany(t[0]->index) == t[2]->index);
	CHECK(GetParentCompany(t[2]->index) == CompanyID::Invalid());
	t.CheckTotals();
}

/* Stage 2: the stock market. */

namespace {

/**
 * Give a company a history which makes its earnings worth 975,000: a yearly profit of 250,000 and the dividend rate of
 * a new listing. Its money, 1,000,000 for a test company, comes on top of this.
 */
void SetValuationMillion(Company *c)
{
	c->num_valid_stat_ent = 8;
	for (uint i = 0; i < 8; i++) {
		c->old_economy[i].income = 62500;
		c->old_economy[i].expenses = 0;
		c->old_economy[i].company_value = 0;
	}
	c->dividend_rate = SHARE_LISTING_DIVIDEND;
	c->dividend_paid = SHARE_LISTING_DIVIDEND * SHARE_DIVIDEND_UNITS;
	InitShareHistory(c);
}

/** The part of the valuation of a company which does not follow the price curve. */
Money FlatPart(const Company *c)
{
	return GetShareFlatPart(c, c->dividend_paid);
}

/** Give a company a ship, which counts for as much as it sells for. */
struct ShareTestShip {
	Ship *ship;

	ShareTestShip(const Company *c, Money value) : ship(Ship::Create())
	{
		this->ship->owner = c->index;
		this->ship->value = value;
	}

	~ShareTestShip()
	{
		_vehicle_pool.CleanPool();
	}
};

/** Send as much money as the company can, and get the amount which arrived. */
Money SendAll(uint from, uint to)
{
	_current_company = CompanyID(from);
	int64_t low = 0;
	int64_t high = std::max<int64_t>(static_cast<int64_t>(GetShareFunds(CompanyID(from))), 0);
	while (low < high) {
		const int64_t middle = low + (high - low + 1) / 2;
		if (Command<Commands::GiveMoney>::Do(DoCommandFlags{}, Money{middle}, CompanyID(to)).Succeeded()) {
			low = middle;
		} else {
			high = middle - 1;
		}
	}
	if (low == 0) return 0;
	const Money before = Company::Get(CompanyID(to))->money;
	const CommandCost cost = Command<Commands::GiveMoney>::Do(DoCommandFlag::Execute, Money{low}, CompanyID(to));
	REQUIRE(cost.Succeeded());
	return Company::Get(CompanyID(to))->money - before;
}

/** Companies with a valuation, and a market with money. */
struct ShareTestMarket : ShareTestCompanies {
	ShareTestMarket(uint count) : ShareTestCompanies(count)
	{
		/* Random moves of the prices and recessions are tested on their own. */
		_settings_game.economy.share_speculation = false;
		_economy.fluct = 100;
		_settings_game.economy.min_years_for_shares = 0;
		for (Company *c : this->companies) SetValuationMillion(c);
		_share_state.market_cash = 10000000;
	}

	/** Money of all companies and of the market. */
	Money AllMoney() const { return this->TotalMoney() + _share_state.market_cash; }
};

} // namespace

TEST_CASE("Shares - valuation follows profit, dividend rate, money and property", "[shares]")
{
	ShareTestMarket t(1);
	t[0]->money = 0;
	CHECK(GetShareExpectedProfit(t[0]) == 250000);
	CHECK(GetShareValuation(t[0]) == 975000);
	CHECK(FlatPart(t[0]) == 350000);
	CHECK(CalculateShareValuation(-500, -500, 100 * SHARE_DIVIDEND_UNITS, -500) == Money{SHARE_MIN_VALUATION});
	CHECK(CalculateShareValuation(1000000, 1000000, 0, 500000) == 3000000);
	CHECK(CalculateShareValuation(1000000, 1000000, 100 * SHARE_DIVIDEND_UNITS, 500000) == 7000000);
	CHECK(CalculateShareValuation(250000, 250000, 35 * SHARE_DIVIDEND_UNITS, 0) == 975000);
	CHECK(CalculateShareValuation(INT64_MAX / 4, INT64_MAX / 4, 100 * SHARE_DIVIDEND_UNITS, INT64_MAX / 4) == Money{SHARE_MAX_VALUATION});

	/* Money counts as it is, and only the loan it does not cover is taken off. */
	t[0]->money = 400000;
	CHECK(GetShareValuation(t[0]) == 1375000);
	CHECK(FlatPart(t[0]) == 750000);
	t[0]->current_loan = 500000;
	CHECK(GetShareValuation(t[0]) == 975000);
	t[0]->money = 0;
	t[0]->current_loan = 0;

	/* Growth of the income over the year before raises the expected profit, at most to double. */
	t[0]->share_history.assign(SHARE_HISTORY_MONTHS, {10000, -5000, 0});
	CHECK(GetShareExpectedProfit(t[0]) == 60000);
	for (uint i = 0; i < 12; i++) t[0]->share_history[i].income = 15000;
	CHECK(GetShareExpectedProfit(t[0]) == 180000);
	/* The dividend rate counts only with the profit which was made. */
	CHECK(GetShareDividendProfit(t[0]) == 120000);
	CHECK(FlatPart(t[0]) == 168000);
	CHECK(GetShareValuation(t[0]) == 180000 * 5 / 2 + 168000);
	for (uint i = 0; i < 12; i++) t[0]->share_history[i].income = 50000;
	CHECK(GetShareExpectedProfit(t[0]) == 1080000);
	for (uint i = 0; i < 12; i++) t[0]->share_history[i].income = 0;
	CHECK(GetShareExpectedProfit(t[0]) == 0);

	/* The running month counts at once. */
	t[0]->share_history.assign(SHARE_HISTORY_MONTHS, {10000, -5000, 0});
	t[0]->cur_economy.income = 1000;
	CHECK(GetShareExpectedProfit(t[0]) > 60000);

	CHECK(ShareMarketInflow(1000, 1 << 16) == 2000);
	CHECK(ShareMarketInflow(0, 1 << 16) == 0);
	CHECK(ShareMarketInflow(1000, 3 << 15) == 3000);
}

TEST_CASE("Shares - round trips and split orders never make a profit", "[shares]")
{
	const uint32_t blocks[] = {1, 2, 7, 100, 2500, 10000};

	/* Without a flat part, with half of the valuation spread evenly, and with all of it. */
	for (const auto &[v, flat] : std::vector<std::pair<Money, Money>>{{10000, 0}, {12345, 6000}, {1000000, 0}, {1000000, 1000000},
			{987654321, 500000000}, {SHARE_MAX_VALUATION, SHARE_MAX_VALUATION / 2}}) {
		CHECK(ShareMarketBuyCost(v, flat, 10000, 10000, 10000) > v);
		CHECK(ShareMarketSellProceeds(v, flat, 10000, 0, 10000) < v);
		for (uint16_t n : blocks) {
			for (uint x = n; x <= SHARES_INITIAL; x += 997) {
				/* Buy and sell again, or sell and buy again, both return the market to where it was. */
				CHECK(ShareMarketBuyCost(v, flat, 10000, x, n) > ShareMarketSellProceeds(v, flat, 10000, x - n, n));
				/* A later share is never cheaper to buy while buying. */
				if (x >= 2) CHECK(ShareMarketBuyCost(v, flat, 10000, x, 1) <= ShareMarketBuyCost(v, flat, 10000, x - 1, 1));
			}
		}

		/* Splitting an order into small pieces does not help. */
		Money bought = 0;
		Money sold = 0;
		for (uint x = 5000; x > 3000; x -= 10) bought += ShareMarketBuyCost(v, flat, 10000, x, 10);
		for (uint x = 3000; x < 5000; x += 10) sold += ShareMarketSellProceeds(v, flat, 10000, x, 10);
		CHECK(bought >= ShareMarketBuyCost(v, flat, 10000, 5000, 2000));
		CHECK(sold <= ShareMarketSellProceeds(v, flat, 10000, 3000, 2000));
		CHECK(bought > sold);
	}
}

TEST_CASE("Shares - going public and trading with the market", "[shares]")
{
	ShareTestMarket t(3);
	const Money total = t.AllMoney();

	/* Private companies cannot be traded on the market. */
	CHECK(RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), true, uint32_t{1}, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_SHARES_NOT_PUBLIC);

	_settings_game.economy.min_years_for_shares = 3;
	CHECK(RunAs<Commands::SharePublish>(0, uint32_t{4000}, Money{0}).Failed());
	_settings_game.economy.min_years_for_shares = 0;
	_share_state.market_cash = 100;
	CHECK(RunAs<Commands::SharePublish>(0, uint32_t{4000}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_MARKET_FUNDS);
	_share_state.market_cash = 10000000;
	CHECK(RunAs<Commands::SharePublish>(0, uint32_t{4000}, Money{802676}).GetErrorMessage() == STR_ERROR_SHARES_PRICE_LIMIT);
	CHECK(RunAs<Commands::SharePublish>(0, uint32_t{4000}, Money{802675}).GetCost() == -802675);
	CHECK(t[0]->dividend_rate == SHARE_LISTING_DIVIDEND);
	CHECK(t[0]->money == 1000000 + 802675);
	CHECK(t[0]->shares_public);
	CHECK(t[0]->shares.Get(SHARE_HOLDER_MARKET) == 4000);
	CHECK(t.AllMoney() == total);

	/* Buying and selling the same shares loses money to the market. */
	const CommandCost bought = RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), true, uint32_t{1000}, Money{INT64_MAX});
	REQUIRE(bought.Succeeded());
	const CommandCost sold = RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), false, uint32_t{1000}, Money{0});
	REQUIRE(sold.Succeeded());
	CHECK(t[1]->money < 1000000);
	CHECK(t[0]->shares.Get(SHARE_HOLDER_MARKET) == 4000);
	CHECK(t.AllMoney() == total);

	CHECK(RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), true, uint32_t{4001}, Money{INT64_MAX}).Failed());
	CHECK(RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), true, uint32_t{1000}, Money{1}).GetErrorMessage() == STR_ERROR_SHARES_PRICE_LIMIT);
	CHECK(RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), false, uint32_t{1}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_NOT_ENOUGH);

	/* A public company needs no approval for transfers between others. */
	CHECK(Trade(0, 1, 0, 6000, 0).Succeeded());
	CHECK(RunAs<Commands::ShareOfferCreate>(1, CompanyID(2), CompanyID(0), uint32_t{100}, Money{0}).Succeeded());
	CHECK(RunAs<Commands::ShareOfferRespond>(2, _share_state.offers.back().id, ShareOfferAction::Accept).Succeeded());

	/* The market does not help to create parent cycles. */
	CHECK(RunAs<Commands::SharePublish>(1, uint32_t{6000}, Money{0}).Succeeded());
	CHECK(RunAs<Commands::ShareMarketTrade>(0, CompanyID(1), true, uint32_t{5001}, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_SHARES_PARENT_CYCLE);
	t.CheckTotals();
}

TEST_CASE("Shares - tender offer with a forced purchase at two thirds", "[shares]")
{
	ShareTestMarket t(3);
	t[0]->money = 3000000;
	t[1]->money = 0;
	REQUIRE(RunAs<Commands::SharePublish>(1, uint32_t{4000}, Money{0}).Succeeded());
	REQUIRE(MarketTrade(2, 1, true, 1000).Succeeded());
	const Money total = t.AllMoney();
	const Money issuer_money = t[1]->money;
	const Money holder_money = t[2]->money;

	CHECK(ShareMinimumPrivatisationPrice(1000000, 350000, 10000, 4000) == 114);
	CHECK(RunAs<Commands::ShareTenderCreate>(0, CompanyID(1), Money{100}, true).GetErrorMessage() == STR_ERROR_SHARES_PRICE_TOO_LOW);
	CHECK(RunAs<Commands::ShareTenderCreate>(2, CompanyID(1), Money{400}, true).GetErrorMessage() == STR_ERROR_SHARES_TENDER_FUNDS);

	const CommandCost created = RunAs<Commands::ShareTenderCreate>(0, CompanyID(1), Money{200}, true);
	REQUIRE(created.Succeeded());
	CHECK(created.GetCost() == 3000 * 200);
	CHECK(t[1]->shares.Get(t[0]->index) == 3000);
	CHECK(t[1]->shares.Get(SHARE_HOLDER_MARKET) == 0);
	CHECK(t.AllMoney() == total);
	REQUIRE(_share_state.tenders.size() == 1);
	CHECK(RunAs<Commands::ShareTenderCreate>(0, CompanyID(1), Money{250}, false).GetErrorMessage() == STR_ERROR_SHARES_TENDER_EXISTS);
	const ShareOfferID id = _share_state.tenders.back().id;

	/* Holders decide themselves. */
	CHECK(t[1]->shares.Get(t[1]->index) == 6000);
	CHECK(RunAs<Commands::ShareTenderRespond>(0, id, ShareTenderAction::Accept, uint32_t{1}).Failed());
	CHECK(RunAs<Commands::ShareTenderRespond>(2, id, ShareTenderAction::Withdraw, uint32_t{0}).Failed());

	/* 3000 + 4000 shares are more than two thirds, so the other company is bought out as well. The shares which the
	 * company keeps itself stay with it. */
	const CommandCost accepted = RunAs<Commands::ShareTenderRespond>(1, id, ShareTenderAction::Accept, uint32_t{4000});
	REQUIRE(accepted.Succeeded());
	CHECK(accepted.GetCost() == -4000 * 200);
	CHECK(t[1]->shares.Get(t[0]->index) == 8000);
	CHECK(t[1]->shares.Get(t[1]->index) == 2000);
	CHECK_FALSE(t[1]->shares_public);
	CHECK(_share_state.tenders.empty());
	CHECK(t[1]->money == issuer_money + 4000 * 200);
	CHECK(t[2]->money == holder_money + 1000 * 200);
	CHECK(t[0]->money == 3000000 - 8000 * 200);
	CHECK(GetParentCompany(t[1]->index) == t[0]->index);
	CHECK(t.AllMoney() == total);
	/* The parent cannot take the money while the company has shares of its own. */
	CHECK_FALSE(IsShareParentPlayer(t[0]->index, t[1]->index));
}

TEST_CASE("Shares - tender offers without going private, expiry and removal", "[shares]")
{
	ShareTestMarket t(3);
	t[1]->money = 0;
	REQUIRE(RunAs<Commands::SharePublish>(1, uint32_t{4000}, Money{0}).Succeeded());
	const Money total = t.AllMoney();

	/* The market only sells what it would not sell for less. */
	const CommandCost created = RunAs<Commands::ShareTenderCreate>(0, CompanyID(1), Money{151}, false);
	REQUIRE(created.Succeeded());
	const uint32_t bought = t[1]->shares.Get(t[0]->index);
	CHECK(bought > 0);
	CHECK(bought < 4000);
	CHECK(created.GetCost() == Money{int64_t{bought} * 151});
	CHECK(GetShareBuyCost(t[1], 1) > 151);
	CHECK(t.AllMoney() == total);

	SharesMonthlyLoop();
	SharesMonthlyLoop();
	CHECK(_share_state.tenders.size() == 1);
	SharesMonthlyLoop();
	CHECK(_share_state.tenders.empty());
	/* The price moves with the mood of the market, so the market may have sold a few more. */
	const uint32_t held = t[1]->shares.Get(t[0]->index);
	CHECK(held >= bought);
	CHECK(t.AllMoney() == total);

	REQUIRE(RunAs<Commands::ShareTenderCreate>(2, CompanyID(1), Money{1}, false).Succeeded());
	CHECK(RunAs<Commands::ShareTenderRespond>(2, _share_state.tenders.back().id, ShareTenderAction::Withdraw, uint32_t{0}).Succeeded());
	CHECK(_share_state.tenders.empty());

	/* Rounding to whole money units does not stop the market when a share is worth about one unit. */
	CHECK(ShareMarketSharesForPrice(SHARE_MIN_VALUATION, 0, 10000, 1700, 2) == 1700);
	CHECK(ShareMarketSharesForPrice(SHARE_MIN_VALUATION, 0, 10000, 1700, 1) == 0);
	CHECK(ShareMarketSharesForPrice(SHARE_MIN_VALUATION, 0, 10000, 10000, 2) == 10000);
	CHECK(ShareMinimumPrivatisationPrice(SHARE_MIN_VALUATION, 0, 10000, 0) == 2);

	/* Removing a company ends its tender offers and takes its shares off the market. */
	REQUIRE(RunAs<Commands::ShareTenderCreate>(2, CompanyID(1), Money{1}, false).Succeeded());
	/* A company with other shareholders cannot make a tender offer, not even for its own shares. */
	t[1]->shares.Move(t[1]->index, t[0]->index, t[1]->shares.Get(t[1]->index) / 2);
	CHECK(RunAs<Commands::ShareTenderCreate>(1, CompanyID(1), Money{1}, false).GetErrorMessage() == STR_ERROR_SHARES_SUBSIDIARY_MONEY);
	RemoveCompanyFromShares(t[1]->index, INVALID_OWNER);
	CHECK(_share_state.tenders.empty());
	CHECK(t[1]->shares.Get(SHARE_HOLDER_MARKET) == 0);
	CHECK_FALSE(t[1]->shares_public);
	t.CheckTotals();
}

TEST_CASE("Shares - dividends", "[shares]")
{
	ShareTestMarket t(3);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{2000}, Money{0}).Succeeded());
	REQUIRE(Trade(0, 1, 0, 3000, 0).Succeeded());
	CHECK(t[0]->dividend_paid == 35 * SHARE_DIVIDEND_UNITS);
	CHECK(RunAs<Commands::ShareSetDividend>(0, uint8_t{101}).Failed());
	REQUIRE(RunAs<Commands::ShareSetDividend>(0, uint8_t{50}).Succeeded());

	/* The paid rate moves by 2% of the difference each month, in both directions. */
	CHECK(t[0]->dividend_paid == 35 * SHARE_DIVIDEND_UNITS);
	CHECK(StepShareDividend(350000, 50) == 353000);
	CHECK(StepShareDividend(500000, 0) == 490000);
	CHECK(StepShareDividend(500000, 50) == 500000);
	uint32_t rate = 350000;
	for (uint i = 0; i < 2000; i++) rate = StepShareDividend(rate, 50);
	CHECK(rate == 500000);

	t[0]->dividend_paid = 50 * SHARE_DIVIDEND_UNITS;
	const Money total = t.AllMoney();
	const Money cash = _share_state.market_cash;
	const Money payer = t[0]->money;

	/* A loss pays nothing. */
	t[0]->old_economy[0].income = 1000;
	t[0]->old_economy[0].expenses = -2000;
	PayShareDividends();
	CHECK(t[1]->money == 1000000);
	CHECK(_share_state.market_cash == cash);

	t[0]->old_economy[0].income = 10000;
	t[0]->old_economy[0].expenses = 0;
	PayShareDividends();
	CHECK(t[1]->money == 1000000 + 1500);
	CHECK(_share_state.market_cash == cash + 1000);
	CHECK(t[0]->money == payer - 2500);
	CHECK(t.AllMoney() == total);

	/* Like running costs they are paid even without the money. */
	t[0]->money = 100;
	const Money poor_total = t.AllMoney();
	PayShareDividends();
	CHECK(t[0]->money == -2400);
	CHECK(t[1]->money == 1000000 + 3000);
	CHECK(t.AllMoney() == poor_total);
}

/* Borrowed money, companies which disappear, and giving money. */

TEST_CASE("Shares - borrowed money cannot pay for shares", "[shares]")
{
	ShareTestMarket t(3);
	/* Company 1 has taken a loan and owns nothing else. */
	t[1]->money = 300000;
	t[1]->current_loan = 300000;
	const Money seller_money = t[0]->money;

	/* A bilateral offer. */
	REQUIRE(RunAs<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(0), uint32_t{1}, Money{300000}).Succeeded());
	const ShareOfferID offer = _share_state.offers.back().id;
	CHECK(RunAs<Commands::ShareOfferRespond>(1, offer, ShareOfferAction::Accept).GetErrorMessage() == STR_ERROR_SHARES_OWN_FUNDS);
	CHECK(t[1]->money == 300000);
	CHECK(t[0]->money == seller_money);

	/* A tender offer of the company with the loan, which another company wants to accept. */
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{2000}, Money{0}).Succeeded());
	REQUIRE(RunAs<Commands::ShareTenderCreate>(1, CompanyID(0), Money{300000}, false).Succeeded());
	CHECK(t[0]->shares.Get(t[1]->index) == 0);
	const ShareOfferID tender = _share_state.tenders.back().id;
	CHECK(RunAs<Commands::ShareTenderRespond>(0, tender, ShareTenderAction::Accept, uint32_t{1}).GetErrorMessage() == STR_ERROR_SHARES_TENDER_FUNDS);
	SharesMonthlyLoop();
	CHECK(t[0]->shares.Get(t[1]->index) == 0);
	CHECK(t[1]->money == 300000);
	CHECK(RunAs<Commands::ShareTenderRespond>(1, tender, ShareTenderAction::Withdraw, uint32_t{0}).Succeeded());
	CHECK(RunAs<Commands::ShareTenderCreate>(1, CompanyID(0), Money{300000}, true).GetErrorMessage() == STR_ERROR_SHARES_TENDER_FUNDS);

	/* Buying from the market. */
	CHECK(RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), true, uint32_t{100}, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_SHARES_OWN_FUNDS);

	/* Money above the loan can be used, the loan itself still cannot. */
	t[1]->money = 330000;
	CHECK(RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), true, uint32_t{100}, Money{INT64_MAX}).Succeeded());
	REQUIRE(RunAs<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(0), uint32_t{1}, Money{20001}).Succeeded());
	CHECK(RunAs<Commands::ShareOfferRespond>(1, _share_state.offers.back().id, ShareOfferAction::Accept).GetErrorMessage() == STR_ERROR_SHARES_OWN_FUNDS);
}

TEST_CASE("Shares - a removed company leaves its shares to the market", "[shares]")
{
	ShareTestMarket t(3);
	/* Company 1 pays for shares of the private company 0 and then disappears. */
	REQUIRE(Trade(0, 1, 0, 6000, 500000).Succeeded());
	RemoveCompanyFromShares(t[1]->index, INVALID_OWNER);
	CHECK(t[0]->shares.Get(t[0]->index) == 4000);
	CHECK(t[0]->shares.Get(SHARE_HOLDER_MARKET) == 6000);
	CHECK_FALSE(t[0]->shares_public);
	t.CheckTotals();

	/* The company does not get them for free, and others cannot buy shares of a private company. */
	CHECK(RunAs<Commands::ShareMarketTrade>(0, CompanyID(0), false, uint32_t{1}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_NOT_PUBLIC);
	CHECK(RunAs<Commands::ShareMarketTrade>(2, CompanyID(0), true, uint32_t{1}, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_SHARES_NOT_PUBLIC);
	CHECK(RunAs<Commands::ShareTenderCreate>(2, CompanyID(0), Money{200}, false).GetErrorMessage() == STR_ERROR_SHARES_NOT_PUBLIC);

	const Money total = t.AllMoney();
	const Money money = t[0]->money;
	const CommandCost bought = RunAs<Commands::ShareMarketTrade>(0, CompanyID(0), true, uint32_t{2000}, Money{INT64_MAX});
	REQUIRE(bought.Succeeded());
	CHECK(bought.GetCost() > 0);
	CHECK(t[0]->money < money);
	CHECK(t[0]->shares.Get(t[0]->index) == 6000);
	CHECK(t.AllMoney() == total);

	/* Going public makes the remaining market shares tradable, without selling further ones. */
	CHECK(RunAs<Commands::SharePublish>(0, uint32_t{0}, Money{0}).Succeeded());
	CHECK(t[0]->shares_public);
	CHECK(t[0]->shares.Get(SHARE_HOLDER_MARKET) == 4000);
	CHECK(RunAs<Commands::ShareMarketTrade>(2, CompanyID(0), true, uint32_t{1}, Money{INT64_MAX}).Succeeded());
	/* Without shares on the market there is nothing to publish. */
	CHECK(RunAs<Commands::SharePublish>(2, uint32_t{0}, Money{0}).Failed());
}

/** A company with vehicles and stations worth 1000. */
struct ShareTestAssets {
	AutoRestoreBackup<Money> price{_price[Price::StationValue], Money{40}};

	ShareTestAssets(const Company *c)
	{
		Station *st = Station::Create(INVALID_TILE);
		st->owner = c->index;
		st->facilities.Set(StationFacility::Train);
	}

	~ShareTestAssets()
	{
		_station_pool.CleanPool();
	}
};

TEST_CASE("Shares - buying a bankrupt company does not give its shares", "[shares]")
{
	ShareTestCompanies t(3);
	ShareTestAssets assets(t[2]);
	AutoRestoreBackup<CompanyID> local(_local_company, COMPANY_SPECTATOR);
	REQUIRE(Trade(2, 1, 2, 3000, 0).Succeeded());
	t[1]->money = 500;
	t[2]->money = 0;
	CHECK(CalculateCompanyValue(t[1]) == 800);

	/* The price of a company for sale does not include the shares it holds. */
	REQUIRE(RunAs<Commands::CompanyControl>(0, CompanyCtrlAction::Sale, CompanyID(1), CompanyRemoveReason::None, ClientID::Invalid, CompanyID::Invalid()).Succeeded());
	CHECK(t[1]->bankrupt_value == 500);

	t[1]->bankrupt_asked.Set(CompanyID(0));
	_current_company = CompanyID(0);
	const CommandCost cost = Command<Commands::BuyCompany>::Do({}, CompanyID(1), false);
	REQUIRE(cost.Succeeded());
	CHECK(cost.GetCost() == 500);

	/* The news of a purchase needs a loaded language, so only the handover itself is run here. It walks over the map. */
	AllocateMap(64, 64);
	ChangeOwnershipOfBoughtCompany(CompanyID(1), CompanyID(0));
	CHECK(t[2]->shares.Get(t[0]->index) == 0);
	CHECK(t[2]->shares.Get(SHARE_HOLDER_MARKET) == 3000);
}

TEST_CASE("Shares - no direct trade while giving money is disabled", "[shares]")
{
	ShareTestMarket t(3);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{4000}, Money{0}).Succeeded());
	REQUIRE(RunAs<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(0), uint32_t{1}, Money{500000}).Succeeded());
	const ShareOfferID offer = _share_state.offers.back().id;
	/* Below the market price, so only other companies could accept it. */
	REQUIRE(RunAs<Commands::ShareTenderCreate>(1, CompanyID(0), Money{50}, false).Succeeded());
	const ShareOfferID tender = _share_state.tenders.back().id;
	_settings_game.economy.give_money = false;
	const Money first = t[0]->money;
	const Money second = t[1]->money;

	CHECK(RunAs<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(0), uint32_t{1}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_NO_DIRECT_TRADE);
	CHECK(RunAs<Commands::ShareOfferRespond>(1, offer, ShareOfferAction::Accept).GetErrorMessage() == STR_ERROR_SHARES_NO_DIRECT_TRADE);
	CHECK(RunAs<Commands::ShareTenderRespond>(0, tender, ShareTenderAction::Accept, uint32_t{1}).GetErrorMessage() == STR_ERROR_SHARES_NO_DIRECT_TRADE);
	CHECK(t[0]->money == first);
	CHECK(t[1]->money == second);
	CHECK(RunAs<Commands::ShareOfferRespond>(0, offer, ShareOfferAction::Cancel).Succeeded());

	/* A forced purchase would pay the other companies the price the offering company names. */
	_share_state.tenders.clear();
	t[2]->money = 100000000;
	_settings_game.economy.give_money = true;
	REQUIRE(Trade(0, 1, 0, 1, 0).Succeeded());
	_settings_game.economy.give_money = false;
	CHECK(RunAs<Commands::ShareTenderCreate>(2, CompanyID(0), Money{5000}, true).GetErrorMessage() == STR_ERROR_SHARES_NO_DIRECT_TRADE);
	_share_state.tenders.push_back({999, CompanyID(2), CompanyID(0), Money{5000}, true, 3, 4000});
	const Money holder = t[1]->money;
	const Money issuer = t[0]->money;
	SharesMonthlyLoop();
	CHECK(t[1]->money == holder);
	CHECK(t[0]->money == issuer);
	CHECK(t[0]->shares.Get(t[1]->index) == 1);
}

/* Valuation over time. */

namespace {

/**
 * One month of the economy, in the order of the monthly loop of the game. The mood of the whole market stays where it
 * is, the random moves are tested on their own.
 * @param month Number of the month, the quarter ends after every third one.
 */
void PassMonth(uint month)
{
	RecordShareMonths();
	if (month % 3 == 2) {
		for (Company *c : Company::Iterate()) {
			std::copy_backward(c->old_economy.data(), c->old_economy.data() + MAX_HISTORY_QUARTERS - 1, c->old_economy.data() + MAX_HISTORY_QUARTERS);
			c->old_economy[0] = c->cur_economy;
			c->old_economy[0].company_value = CalculateCompanyValue(c);
			c->cur_economy = {};
			c->share_seen_income = 0;
			c->share_seen_expenses = 0;
			if (c->num_valid_stat_ent != MAX_HISTORY_QUARTERS) c->num_valid_stat_ent++;
		}
		PayShareDividends();
	}
	const int32_t wave = _share_state.wave;
	SharesMonthlyLoop();
	_share_state.wave = wave;
}

/** A month in which a company earns money. */
void Earn(Company *c, Money income)
{
	c->cur_economy.income += income;
	c->money += income;
}

} // namespace

TEST_CASE("Shares - money, vehicles and debts count as they are now", "[shares]")
{
	ShareTestMarket t(2);
	for (Company *c : {t[0], t[1]}) {
		c->share_history.clear();
		c->num_valid_stat_ent = 0;
	}
	t[0]->money = 0;
	CHECK(GetShareValuation(t[0]) == Money{SHARE_MIN_VALUATION});
	t[0]->money = 5000000;
	CHECK(GetShareValuation(t[0]) == 5000000);
	/* Neither the mood of the market nor the price curve change what money is worth. */
	_settings_game.economy.share_speculation = true;
	t[0]->share_mood = 500;
	_share_state.wave = -300;
	CHECK(GetShareValuation(t[0]) == 5000000);
	CHECK(GetSharePrice(t[0], 10000) == 5000000);
	t[0]->shares.Move(t[0]->index, SHARE_HOLDER_MARKET, 9000);
	CHECK(GetSharePrice(t[0], 10000) == 5000000);
	t[0]->current_loan = 1000000;
	CHECK(GetShareValuation(t[0]) == 4000000);

	/* A vehicle counts for what it sells for, so buying and selling it does not move the price. */
	{
		ShareTestShip ship(t[0], 300000);
		t[0]->money -= 300000;
		CHECK(GetShareValuation(t[0]) == 4000000);
		/* Also when it was paid for with a loan. */
		t[0]->money = 0;
		t[0]->current_loan = 100000;
		CHECK(GetShareValuation(t[0]) == 200000);
	}
	CHECK(GetShareValuation(t[0]) == Money{SHARE_MIN_VALUATION});

	/* Stations cannot be sold, so building them raises nothing. */
	t[0]->money = 1000000;
	t[0]->current_loan = 0;
	ShareTestAssets stations(t[0]);
	CHECK(GetShareValuation(t[0]) == 1000000);

	/* Dividends of the running quarter which others will get are owed already. */
	t[0]->dividend_paid = 100 * SHARE_DIVIDEND_UNITS;
	t[0]->cur_economy.income = 200000;
	CHECK(GetShareBalance(t[0], t[0]->dividend_paid) == 1000000 - 180000);
	t[0]->shares.Reset(t[0]->index);
	CHECK(GetShareBalance(t[0], t[0]->dividend_paid) == 1000000);
}

TEST_CASE("Shares - buying and moving shares does not change the price of the holder", "[shares]")
{
	{
		ShareTestMarket t(3);
		REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{10000}, Money{0}).Succeeded());
		t[1]->money = 5000000;
		const Money before = GetShareValuation(t[1]);
		const Money paid = GetShareBuyCost(t[0], 3000);
		REQUIRE(MarketTrade(1, 0, true, 3000).Succeeded());
		/* Only the difference between buying and selling price is lost, at most 3% and the rounding. */
		CHECK(GetShareValuation(t[1]) <= before);
		CHECK(GetShareValuation(t[1]) >= before - Money{static_cast<int64_t>(paid) * 3 / 100 + 10});

		/* The same shares are worth the same when they are divided among companies. */
		const Money together = GetShareValuation(t[1]);
		REQUIRE(Trade(1, 2, 2, 0, 0).Failed());
		t[2]->shares.Move(t[2]->index, t[1]->index, SHARES_INITIAL);
		const Money with_child = GetShareValuation(t[1]);
		CHECK(with_child > together);
		REQUIRE(Trade(1, 2, 0, 1500, 0).Succeeded());
		CHECK(GetShareValuation(t[1]) <= with_child);
		CHECK(GetShareValuation(t[1]) >= with_child - Money{2});
	}

	/* With shares left at the company itself, a purchase from the market moves the value of the holder a little. */
	ShareTestMarket u(2);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{5000}, Money{0}).Succeeded());
	u[1]->money = 5000000;
	const Money start = GetShareValuation(u[1]);
	const Money cost = GetShareBuyCost(u[0], 3000);
	REQUIRE(MarketTrade(1, 0, true, 3000).Succeeded());
	const int64_t lost = static_cast<int64_t>(start - GetShareValuation(u[1]));
	WARN("buying 3000 of 10000 shares for " << static_cast<int64_t>(cost) << " while the company keeps 5000 lowers the value of the buyer by " << lost);
	CHECK(lost >= 0);
	CHECK(lost * 10 < static_cast<int64_t>(cost) * 2);
}

TEST_CASE("Shares - buying just before the end of a quarter does not pay", "[shares]")
{
	ShareTestMarket t(2);
	/* A fast growing company: the income rises by two percent of the first one each month and is all kept. */
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{5000}, Money{0}).Succeeded());
	t[1]->money = 100000000;
	int64_t largest_quarter_end = INT64_MIN;
	int64_t largest_other = INT64_MIN;
	const auto day = EconTime::Detail::now.econ_ymd.day;
	Money income = 20000;
	for (uint month = 0; month < 72; month++) {
		income += 400;
		Earn(t[0], income);
		EconTime::Detail::now.econ_ymd.day = 30;
		const int64_t price = static_cast<int64_t>(GetShareValuation(t[0]));
		const Money money = t[1]->money;
		const bool trade = month >= 24;
		if (trade) REQUIRE(MarketTrade(1, 0, true, 1000).Succeeded());
		PassMonth(month);
		EconTime::Detail::now.econ_ymd.day = 1;
		if (trade) {
			REQUIRE(MarketTrade(1, 0, false, 1000).Succeeded());
			CHECK(t[1]->money < money);
			const int64_t step = (static_cast<int64_t>(GetShareValuation(t[0])) - price) * 1000 / price;
			int64_t &largest = month % 3 == 2 ? largest_quarter_end : largest_other;
			largest = std::max(largest, step);
		}
	}
	EconTime::Detail::now.econ_ymd.day = day;
	WARN("largest monthly price step in thousandths: at quarter ends " << largest_quarter_end << ", otherwise " << largest_other);
	/* A round trip costs 6%. */
	CHECK(largest_quarter_end < 60);
}

TEST_CASE("Shares - buying for the dividend and selling after it does not pay", "[shares]")
{
	for (int32_t mood : {-800, 0, 1000}) {
		ShareTestMarket t(2);
		_settings_game.economy.share_speculation = true;
		REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{10000}, Money{0}).Succeeded());
		t[0]->dividend_rate = 100;
		t[0]->dividend_paid = 100 * SHARE_DIVIDEND_UNITS;
		t[0]->share_mood = mood;
		t[1]->money = 100000000;
		/* The last day of a quarter with the usual profit of 250,000 a year. */
		t[0]->cur_economy.income = 62500;

		const Money total = t.AllMoney();
		const Money money = t[1]->money;
		REQUIRE(MarketTrade(1, 0, true, 5000).Succeeded());
		t[0]->old_economy[0] = t[0]->cur_economy;
		t[0]->cur_economy = {};
		PayShareDividends();
		const Money dividend = Money{62500 / 2};
		REQUIRE(MarketTrade(1, 0, false, 5000).Succeeded());
		WARN("mood " << mood << ": dividend " << static_cast<int64_t>(dividend) << ", result of the round trip " << static_cast<int64_t>(t[1]->money - money));
		CHECK(t[1]->money < money);
		CHECK(t.AllMoney() == total);
	}
}

TEST_CASE("Shares - a low point does not make a forced purchase cheap", "[shares]")
{
	ShareTestMarket t(3);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{10000}, Money{0}).Succeeded());
	t[2]->money = 5000000;
	REQUIRE(MarketTrade(2, 0, true, 3000).Succeeded());
	t[1]->money = 5000000;
	REQUIRE(MarketTrade(1, 0, true, 6000).Succeeded());
	/* Money counts as it is at any time, so look at a company without it. */
	t[0]->money = 0;

	/* A crash of the whole market and of the company. */
	_share_state.wave = -400;
	_settings_game.economy.share_speculation = true;
	t[0]->share_mood = -500;
	CHECK(GetShareValuation(t[0]) < 400000);

	const Money holder = t[2]->money;
	CHECK(RunAs<Commands::ShareTenderCreate>(1, CompanyID(0), Money{45}, true).GetErrorMessage() == STR_ERROR_SHARES_PRICE_TOO_LOW);
	CHECK(t[2]->money == holder);
	/* Paying what the figures of the company are worth still works. */
	CHECK(RunAs<Commands::ShareTenderCreate>(1, CompanyID(0), Money{150}, true).Succeeded());
	CHECK(t[0]->shares.Get(t[2]->index) == 0);
	CHECK(t[2]->money == holder + 3000 * 150);
}

TEST_CASE("Shares - everybody trades at the same price", "[shares]")
{
	/* The company sells 1,000 of its shares itself, or hands them to a friend for nothing who sells them. */
	Money direct;
	Money through_friend;
	{
		ShareTestMarket t(2);
		REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1000}, Money{0}).Succeeded());
		const Money money = t[0]->money;
		REQUIRE(MarketTrade(0, 0, false, 1000).Succeeded());
		direct = t[0]->money - money;
	}
	{
		ShareTestMarket t(2);
		REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1000}, Money{0}).Succeeded());
		REQUIRE(Trade(0, 1, 0, 1000, 0).Succeeded());
		const Money money = t[1]->money;
		REQUIRE(MarketTrade(1, 0, false, 1000).Succeeded());
		through_friend = t[1]->money - money;
	}
	CHECK(direct == through_friend);
	CHECK(direct > 0);

	/* The same for a parent and a subsidiary. */
	ShareTestMarket t(3);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1000}, Money{0}).Succeeded());
	REQUIRE(Trade(0, 1, 0, 6000, 0).Succeeded());
	REQUIRE(Trade(0, 2, 0, 1000, 0).Succeeded());
	const Money parent = t[1]->money;
	const Money stranger = t[2]->money;
	const Money quote = GetShareSaleProceeds(t[0], 500);
	REQUIRE(MarketTrade(1, 0, false, 500).Succeeded());
	CHECK(t[1]->money - parent == quote);
	REQUIRE(MarketTrade(1, 0, true, 500).Succeeded());
	const Money again = GetShareSaleProceeds(t[0], 500);
	REQUIRE(MarketTrade(2, 0, false, 500).Succeeded());
	CHECK(t[2]->money - stranger == again);
}

TEST_CASE("Shares - no way to buy low and sell high at the same moment", "[shares]")
{
	const int32_t moods[] = {-500, 0, 2000};
	const uint8_t rates[] = {0, 35, 100};
	for (int32_t mood : moods) {
		for (uint8_t rate : rates) {
			ShareTestMarket t(3);
			_settings_game.economy.share_speculation = true;
			REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{3000}, Money{0}).Succeeded());
			t[0]->share_mood = mood;
			t[0]->dividend_paid = rate * SHARE_DIVIDEND_UNITS;
			_share_state.market_cash = 1000000000000;
			t[1]->money = 100000000;
			t[0]->money = 100000000;
			const Money total = t.AllMoney();
			const Money group = t[0]->money;
			const Money stranger = t[1]->money;

			/* Buy and sell, sell and buy, issue and buy back. */
			REQUIRE(MarketTrade(1, 0, true, 3000).Succeeded());
			REQUIRE(MarketTrade(1, 0, false, 3000).Succeeded());
			CHECK(t[1]->money < stranger);
			REQUIRE(MarketTrade(0, 0, false, 4000).Succeeded());
			REQUIRE(MarketTrade(0, 0, true, 4000).Succeeded());
			CHECK(t[0]->money < group);
			const Money before_issue = t[0]->money;
			REQUIRE(RunAs<Commands::ShareIssue>(0, uint32_t{5000}, Money{0}).Succeeded());
			REQUIRE(MarketTrade(0, 0, true, 5000).Succeeded());
			CHECK(t[0]->money < before_issue);
			CHECK(t.AllMoney() == total);
		}
	}
}

TEST_CASE("Shares - issuing new shares", "[shares]")
{
	ShareTestMarket t(3);
	CHECK(RunAs<Commands::ShareIssue>(0, uint32_t{1000}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_NOT_PUBLIC);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1000}, Money{0}).Succeeded());
	REQUIRE(Trade(0, 1, 0, 1000, 0).Succeeded());
	REQUIRE(RunAs<Commands::ShareOfferCreate>(1, CompanyID(2), CompanyID(0), uint32_t{100}, Money{5}).Succeeded());

	const Money total = t.AllMoney();
	const Money money = t[0]->money;
	const Money price = GetSharePrice(t[0]);
	const CommandCost issued = RunAs<Commands::ShareIssue>(0, uint32_t{5000}, Money{0});
	REQUIRE(issued.Succeeded());
	CHECK(t[0]->shares.Issued() == 15000);
	CHECK(t[0]->shares.Get(SHARE_HOLDER_MARKET) == 6000);
	CHECK(t[0]->money == money - issued.GetCost());
	CHECK(t.AllMoney() == total);
	/* The holders own a smaller part, and a share is worth less. */
	CHECK(t[0]->shares.Get(t[1]->index) == 1000);
	CHECK(GetSharePrice(t[0]) < price);
	/* Offers made for the old number of shares are gone. */
	CHECK(_share_state.offers.empty());

	/* A company with a parent needs its approval, which is used up. */
	REQUIRE(Trade(0, 1, 0, 7000, 0).Succeeded());
	CHECK(GetParentCompany(t[0]->index) == t[1]->index);
	CHECK(RunAs<Commands::ShareIssue>(0, uint32_t{1000}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_ISSUE_APPROVAL);
	CHECK(RunAs<Commands::ShareIssueApprove>(2, CompanyID(0), uint32_t{1000}).GetErrorMessage() == STR_ERROR_SHARES_NOT_PARENT);
	CHECK(RunAs<Commands::ShareIssueApprove>(0, CompanyID(0), uint32_t{1000}).GetErrorMessage() == STR_ERROR_SHARES_NOT_PARENT);
	REQUIRE(RunAs<Commands::ShareIssueApprove>(1, CompanyID(0), uint32_t{1000}).Succeeded());
	CHECK(RunAs<Commands::ShareIssue>(0, uint32_t{1001}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_ISSUE_APPROVAL);
	REQUIRE(RunAs<Commands::ShareIssue>(0, uint32_t{600}, Money{0}).Succeeded());
	CHECK(t[0]->share_issue_approved == 400);
	CHECK(RunAs<Commands::ShareIssue>(0, uint32_t{600}, Money{0}).Failed());

	CHECK(IsShareGuestForbiddenCommand(Commands::ShareIssue));
	CHECK(IsShareGuestForbiddenCommand(Commands::ShareIssueApprove));
	CHECK(RunAs<Commands::ShareIssue>(0, SHARES_MAX_ISSUED, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_TOO_MANY_SHARES);
}

TEST_CASE("Shares - issuing new shares leaves the value of every share as it is", "[shares]")
{
	ShareTestMarket t(2);
	_share_state.market_cash = 1000000000000;
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{4000}, Money{0}).Succeeded());
	/* Part of a quarter has passed with a profit, of which the dividends are owed. */
	t[0]->cur_economy.income = 62500;
	t[0]->money += 62500;
	/* The value of one share with the dividend it has earned so far. */
	auto value = [&] {
		const int64_t issued = t[0]->shares.Issued();
		return static_cast<double>(static_cast<int64_t>(GetShareValuation(t[0]) + GetShareAccruedDividend(t[0], static_cast<uint32_t>(issued), t[0]->dividend_paid))) / issued;
	};
	uint times = 0;
	for (uint32_t shares : {100U, 1000U, 10000U, 100000U, 1000000U}) {
		for (uint i = 0; i < 10; i++) {
			const double before = value();
			const Money price = GetSharePrice(t[0], 100);
			const Money money = t[0]->money;
			REQUIRE(RunAs<Commands::ShareIssue>(0, shares, Money{0}).Succeeded());
			times++;
			CHECK(value() >= before * 0.9999);
			CHECK(value() <= before * 1.001);
			if (i == 0) {
				WARN("issuing " << shares << " shares raised " << static_cast<int64_t>(t[0]->money - money) << ", the price of 100 shares went from "
						<< static_cast<int64_t>(price) << " to " << static_cast<int64_t>(GetSharePrice(t[0], 100)));
			}
		}
	}
	CHECK(times == 50);
}

/** What company 0 is worth to those who play it: the money it can send away and its own part of the rest. */
static int64_t ExtractWithStake(ShareTestMarket &t)
{
	const Money sent = SendAll(0, 1);
	const int64_t left = static_cast<int64_t>(GetShareValuation(t[0]));
	const int64_t own = MulDivShares(left > SHARE_MIN_VALUATION ? left : 0, t[0]->shares.Get(t[0]->index), t[0]->shares.Issued(), false);
	return static_cast<int64_t>(sent) + own;
}

TEST_CASE("Shares - issuing and then sending the money or buying back does not pay", "[shares]")
{
	int64_t largest = INT64_MIN;
	for (bool profit : {false, true}) {
		for (uint32_t published : {1000U, 5000U, 9000U}) {
			auto setup = [&](ShareTestMarket &t) {
				_share_state.market_cash = 1000000000000;
				if (!profit) t[0]->share_history.clear();
				t[0]->dividend_rate = 0;
				t[0]->dividend_paid = 0;
				REQUIRE(RunAs<Commands::SharePublish>(0, published, Money{0}).Succeeded());
				t[0]->dividend_rate = 0;
				t[0]->dividend_paid = 0;
			};
			int64_t plain;
			{
				ShareTestMarket t(2);
				setup(t);
				plain = ExtractWithStake(t);
			}
			Money plain_sent;
			{
				ShareTestMarket t(2);
				setup(t);
				plain_sent = SendAll(0, 1);
			}
			for (uint32_t issued : {100U, 5000U, 30000U, 1000000U}) {
				{
					ShareTestMarket t(2);
					setup(t);
					REQUIRE(RunAs<Commands::ShareIssue>(0, issued, Money{0}).Succeeded());
					CHECK(ExtractWithStake(t) <= plain + 10);
				}
				{
					/* Issue and buy the shares back at the lower price of the market, several times. */
					ShareTestMarket t(2);
					setup(t);
					uint bought_back = 0;
					for (uint i = 0; i < 3; i++) {
						REQUIRE(RunAs<Commands::ShareIssue>(0, issued, Money{0}).Succeeded());
						if (MarketTrade(0, 0, true, issued).Succeeded()) bought_back++;
					}
					const int64_t after = ExtractWithStake(t);
					if (after - plain > largest) largest = after - plain;
					CHECK(after <= plain + 10);
				}
			}
			/* Buying own shares back and then sending the money does not get more out either. */
			for (uint32_t bought : {100U, 500U, 1000U}) {
				ShareTestMarket t(2);
				setup(t);
				REQUIRE(MarketTrade(0, 0, true, bought).Succeeded());
				CHECK(SendAll(0, 1) <= plain_sent);
			}
		}
	}
	WARN("largest change of what the owners get by issuing and buying back three times: " << largest);
}

TEST_CASE("Shares - a company with money only never gives away more than it had", "[shares]")
{
	for (uint32_t published : {100U, 1000U, 3000U, 5000U, 7000U, 9999U, 10000U}) {
		ShareTestMarket t(2);
		t[0]->share_history.clear();
		t[0]->num_valid_stat_ent = 0;
		t[0]->money = 1000000;
		REQUIRE(RunAs<Commands::SharePublish>(0, published, Money{0}).Succeeded());
		const Money sent = SendAll(0, 1);
		WARN("money only, " << published << " of 10000 shares sold: " << static_cast<int64_t>(sent) << " of the 1000000 can be sent");
		CHECK(sent <= 1000000);
		/* With everything on the market nobody can send it. */
		if (published == 10000) CHECK(sent == 0);
	}
}

TEST_CASE("Shares - taking over a company for its money", "[shares]")
{
	for (uint32_t own : {0U, 1000U, 3000U, 3300U, 3400U, 5000U}) {
		ShareTestMarket t(2);
		t[0]->share_history.clear();
		t[0]->num_valid_stat_ent = 0;
		t[0]->money = 1000000;
		t[0]->shares.Move(t[0]->index, SHARE_HOLDER_MARKET, SHARES_INITIAL - own);
		t[0]->shares_public = true;
		t[1]->money = 10000000;
		REQUIRE(MarketTrade(1, 0, true, SHARES_INITIAL - own).Succeeded());
		/* The buyer asks as parent for as much as it can. */
		int64_t amount = 1000000;
		while (amount > 0 && RunAs<Commands::ShareMoneyRequestAsParent>(0, t[1]->index, Money{amount}).Failed()) amount -= 1000;
		/* What is left of the shares can be sold to the market again. */
		MarketTrade(1, 0, false, SHARES_INITIAL - own);
		const int64_t gain = static_cast<int64_t>(t[1]->money) - 10000000;
		WARN("company with 1000000 keeps " << own << " of 10000 shares: the buyer of the rest gains " << gain);
		/* At most the part which the company itself kept while giving up the majority. */
		if (own == 0 || own > 3333) CHECK(gain <= 0);
		CHECK(gain <= static_cast<int64_t>(own) * 100);
	}
}

TEST_CASE("Shares - lending money for a while or taking it out to buy cheap does not pay", "[shares]")
{
	for (uint32_t traded : {100U, 2000U, 5000U}) {
		for (int64_t lent : {100000, 900000}) {
			{
				/* A partner lends money, the company sells own shares at the higher price, pays back and buys them again. */
				ShareTestMarket t(2);
				t[0]->share_history.clear();
				t[0]->num_valid_stat_ent = 0;
				t[0]->shares_public = true;
				const Money group = t[0]->money + t[1]->money;
				_current_company = t[1]->index;
				const CommandCost gift = Command<Commands::GiveMoney>::Do(DoCommandFlag::Execute, Money{lent}, t[0]->index);
				REQUIRE(gift.Succeeded());
				REQUIRE(MarketTrade(0, 0, false, traded).Succeeded());
				_current_company = t[0]->index;
				const CommandCost back = Command<Commands::GiveMoney>::Do(DoCommandFlag::Execute, Money{lent}, t[1]->index);
				if (back.Succeeded()) {
					REQUIRE(MarketTrade(0, 0, true, traded).Succeeded());
					CHECK(t[0]->money + t[1]->money <= group);
				}
			}

			{
				/* The company takes its money out, buys its shares cheaply, gets the money back and sells them again. */
				ShareTestMarket u(2);
				u[0]->share_history.clear();
				u[0]->num_valid_stat_ent = 0;
				u[0]->shares.Move(u[0]->index, SHARE_HOLDER_MARKET, 5000);
				u[0]->shares_public = true;
				const Money all = u[0]->money + u[1]->money;
				_current_company = u[0]->index;
				const CommandCost out = Command<Commands::GiveMoney>::Do(DoCommandFlag::Execute, Money{lent / 3}, u[1]->index);
				REQUIRE(out.Succeeded());
				if (MarketTrade(0, 0, true, traded).Failed()) continue;
				_current_company = u[1]->index;
				const CommandCost in = Command<Commands::GiveMoney>::Do(DoCommandFlag::Execute, Money{lent / 3}, u[0]->index);
				REQUIRE(in.Succeeded());
				REQUIRE(MarketTrade(0, 0, false, traded).Succeeded());
				CHECK(u[0]->money + u[1]->money <= all);
			}
		}
	}
}

TEST_CASE("Shares - selling just before the end of a quarter and buying back does not pay", "[shares]")
{
	int64_t largest = INT64_MIN;
	for (int32_t mood : {-800, 0, 1000}) {
		for (Money money : {Money{0}, Money{100000}, Money{1000000}}) {
			ShareTestMarket t(2);
			_settings_game.economy.share_speculation = true;
			t[0]->share_mood = mood;
			REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{10000}, Money{0}).Succeeded());
			t[0]->dividend_rate = 100;
			t[0]->dividend_paid = 100 * SHARE_DIVIDEND_UNITS;
			t[1]->money = 100000000;
			REQUIRE(MarketTrade(1, 0, true, 5000).Succeeded());
			t[0]->money = money + 62500;
			t[0]->cur_economy.income = 62500;

			/* The last day of the quarter, then the first day of the next. */
			const auto day = EconTime::Detail::now.econ_ymd.day;
			EconTime::Detail::now.econ_ymd.day = 30;
			const Money before = t[1]->money;
			REQUIRE(MarketTrade(1, 0, false, 5000).Succeeded());
			/* As at the end of a month: the month is recorded before the quarter closes. */
			RecordShareMonths();
			t[0]->old_economy[0] = t[0]->cur_economy;
			t[0]->cur_economy = {};
			t[0]->share_seen_income = 0;
			t[0]->share_seen_expenses = 0;
			PayShareDividends();
			/* Keeping the shares would have brought this much. */
			const Money dividend = 62500 / 2;
			EconTime::Detail::now.econ_ymd.day = 1;
			REQUIRE(MarketTrade(1, 0, true, 5000).Succeeded());
			EconTime::Detail::now.econ_ymd.day = day;
			largest = std::max(largest, static_cast<int64_t>(t[1]->money - before - dividend));
			CHECK(t[1]->money < before + dividend);
		}
	}
	WARN("selling before the end of a quarter and buying back, best result against keeping the shares: " << largest);
}

TEST_CASE("Shares - raising the dividend, selling and lowering it again does not gain", "[shares]")
{
	/* The result of a round, without what the company earns: money from the market less what went back to it. */
	int64_t best = INT64_MIN;
	int64_t best_of_sold = 0;
	uint rounds = 0;
	for (uint8_t low : {uint8_t{0}, uint8_t{35}}) {
		for (uint32_t sold : {100U, 1000U, 3333U, 10000U}) {
			/* Sale at the start, middle and end of a quarter. */
			for (uint offset : {0U, 1U, 2U}) {
				for (uint wait : {0U, 3U, 12U, 36U, 120U, 600U}) {
					ShareTestMarket t(1);
					_share_state.market_cash = 100000000;
					REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1}, Money{0}).Succeeded());
					REQUIRE(MarketTrade(0, 0, true, 1).Succeeded());
					t[0]->share_history.assign(SHARE_HISTORY_MONTHS, {60000, 0, 0});
					/* Nobody else holds shares, so having raised the rate to 100% has cost nothing. */
					t[0]->dividend_rate = 100;
					t[0]->dividend_paid = 100 * SHARE_DIVIDEND_UNITS;
					uint month = 0;
					int64_t earned = 0;
					auto pass = [&](uint months) {
						for (uint end = month + months; month < end; month++) {
							Earn(t[0], 60000);
							earned += 60000;
							PassMonth(month);
						}
					};
					pass(offset);
					const int64_t money = static_cast<int64_t>(t[0]->money);
					earned = 0;
					REQUIRE(MarketTrade(0, 0, false, sold).Succeeded());
					REQUIRE(RunAs<Commands::ShareSetDividend>(0, low).Succeeded());
					pass(wait);
					/* Buying all of them back takes more than the company has, as the price counts its money. */
					if (MarketTrade(0, 0, true, sold).Failed()) continue;
					rounds++;
					/* Profit of the running quarter which is paid for with the shares comes back with its end. */
					pass(3 - month % 3);
					const int64_t result = static_cast<int64_t>(t[0]->money) - money - earned;
					const int64_t per_share = result * 10000 / sold;
					if (per_share > best) {
						best = per_share;
						best_of_sold = sold;
					}
					CHECK(result < 0);
				}
			}
		}
	}
	CHECK(rounds > 50);
	WARN(rounds << " rounds, best result of raising, selling and lowering, per 10000 shares: " << best << " (with " << best_of_sold << " shares); a company worth "
			<< static_cast<int64_t>(CalculateShareValuation(720000, 720000, 100 * SHARE_DIVIDEND_UNITS, 0)));
}

TEST_CASE("Shares - what a year of low profit before selling earns", "[shares]")
{
	/*
	 * The expected profit follows the growth over the year before, so a weak year doubles it for the year after. This
	 * can be used for a gain, but a high dividend rate does not make the gain larger.
	 */
	std::vector<int64_t> gains;
	for (uint8_t rate : {uint8_t{0}, uint8_t{35}, uint8_t{100}}) {
		ShareTestMarket t(1);
		_share_state.market_cash = 100000000;
		REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1}, Money{0}).Succeeded());
		REQUIRE(MarketTrade(0, 0, true, 1).Succeeded());
		t[0]->share_history.assign(SHARE_HISTORY_MONTHS, {60000, 0, 0});
		for (uint i = 0; i < 12; i++) t[0]->share_history[i].income = 60000;
		for (uint i = 12; i < 24; i++) t[0]->share_history[i].income = 30000;
		t[0]->dividend_rate = rate;
		t[0]->dividend_paid = rate * SHARE_DIVIDEND_UNITS;
		const int64_t money = static_cast<int64_t>(t[0]->money);
		REQUIRE(MarketTrade(0, 0, false, 5000).Succeeded());
		REQUIRE(RunAs<Commands::ShareSetDividend>(0, uint8_t{0}).Succeeded());
		int64_t earned = 0;
		for (uint month = 0; month < 120; month++) {
			Earn(t[0], 60000);
			earned += 60000;
			PassMonth(month);
		}
		REQUIRE(MarketTrade(0, 0, true, 5000).Succeeded());
		gains.push_back(static_cast<int64_t>(t[0]->money) - money - earned);
		WARN("paid " << +rate << "%: selling half after a year at half profit and buying back gains " << gains.back() << " (profit given up: 360000)");
	}
	CHECK(gains[1] <= gains[0]);
	CHECK(gains[2] <= gains[0]);
}

TEST_CASE("Shares - what buying before a raised dividend rate earns", "[shares]")
{
	for (uint8_t from : {uint8_t{0}, uint8_t{35}}) {
		for (uint8_t raise : {uint8_t{100}, from}) {
			for (uint hold : {3U, 12U, 36U, 120U}) {
				ShareTestMarket t(2);
				_share_state.market_cash = 100000000;
				t[1]->money = 100000000;
				REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{5000}, Money{0}).Succeeded());
				t[0]->share_history.assign(SHARE_HISTORY_MONTHS, {60000, 0, 0});
				t[0]->dividend_rate = from;
				t[0]->dividend_paid = from * SHARE_DIVIDEND_UNITS;
				const Money money = t[1]->money;
				const Money cost = GetShareBuyCost(t[0], 1000);
				REQUIRE(MarketTrade(1, 0, true, 1000).Succeeded());
				REQUIRE(RunAs<Commands::ShareSetDividend>(0, raise).Succeeded());
				for (uint month = 0; month < hold; month++) {
					Earn(t[0], 60000);
					PassMonth(month);
				}
				const Money dividends = t[1]->money - (money - cost);
				const Money proceeds = GetShareSaleProceeds(t[0], 1000);
				REQUIRE(MarketTrade(1, 0, false, 1000).Succeeded());
				const int64_t price = (static_cast<int64_t>(proceeds) - static_cast<int64_t>(cost)) * 1000 / static_cast<int64_t>(cost);
				const int64_t total = static_cast<int64_t>(t[1]->money - money) * 1000 / static_cast<int64_t>(cost);
				WARN("target " << +from << "% -> " << +raise << "%, held " << hold << " months: cost " << static_cast<int64_t>(cost) << ", price gain "
						<< price << ", with dividends of " << static_cast<int64_t>(dividends) << " in all " << total << " thousandths");
			}
		}
	}
}

TEST_CASE("Shares - buying low and selling later gains nothing on average", "[shares]")
{
	_random.SetSeed(20261228);
	/* Factor of the price of one company every month, for many companies over a long time. */
	static constexpr uint COMPANIES = 500;
	static constexpr uint MONTHS = 1200;
	std::vector<std::vector<uint32_t>> factors(COMPANIES, std::vector<uint32_t>(MONTHS));
	for (auto &path : factors) {
		int32_t wave = 0;
		int32_t mood = 0;
		int32_t bubble = 0;
		for (uint32_t &factor : path) {
			wave = StepShareWalk(wave, 15, -600, 2000, Random());
			const uint32_t walk = Random();
			const uint32_t event = Random();
			StepShareMood(mood, bubble, walk, event);
			factor = GetShareMoodFactor(wave, mood, bubble, false);
		}
	}

	/* Return of a purchase followed by a sale, in thousandths, with the difference between buying and selling price. */
	auto result = [](uint32_t bought, uint32_t sold) { return static_cast<int64_t>(sold) * 970 * 1000 / (static_cast<int64_t>(bought) * 1030) - 1000; };

	for (uint32_t low : {600U, 700U, 850U, 2000000U}) {
		for (uint hold : {3U, 12U, 36U, 0U}) {
			int64_t sum = 0;
			int64_t count = 0;
			for (const auto &path : factors) {
				/* Only months from which even the longest holding ends inside the run, so that no trade is dropped. */
				for (uint month = 24; month + 120 < MONTHS; month++) {
					if (path[month] > low) continue;
					uint sell = month + hold;
					if (hold == 0) {
						/* Wait for the price to be back to normal, at most ten years. */
						for (sell = month + 1; sell < month + 120 && path[sell] < 1000; sell++) {}
					}
					sum += result(path[month], path[sell]);
					count++;
					month = sell;
				}
			}
			REQUIRE(count > 100);
			const int64_t mean = sum / count;
			WARN("buy at " << (low > 10000 ? std::string("any price") : std::to_string(low)) << ", " << (hold == 0 ? std::string("sell at 1000") : std::to_string(hold) + " months later")
					<< ": " << count << " trades, mean " << mean << " thousandths");
			/* With a fair game every strategy loses the difference between buying and selling price. */
			CHECK(mean < 0);
		}
	}
}

TEST_CASE("Shares - sending money with the approval of the shareholders", "[shares]")
{
	ShareTestCompanies t(4);
	_settings_game.economy.min_years_for_shares = 0;
	/* 1 holds 60% of company 0, which holds the rest itself. */
	t[0]->shares.Move(t[0]->index, t[1]->index, 6000);
	CHECK_FALSE(CanPayOutShareFunds(t[0]->index));
	_current_company = t[0]->index;
	CHECK(Command<Commands::GiveMoney>::Do(DoCommandFlags{}, 1000, t[1]->index).Failed());

	CHECK(RunAs<Commands::ShareMoneyRequest>(0, t[2]->index, Money{2000000}).GetErrorMessage() == STR_ERROR_INSUFFICIENT_FUNDS);
	REQUIRE(RunAs<Commands::ShareMoneyRequest>(0, t[2]->index, Money{1000}).Succeeded());
	REQUIRE(_share_state.money_requests.size() == 1);
	CHECK(t[2]->money == 1000000);
	const ShareOfferID id = _share_state.money_requests[0].id;
	/* Only holders can agree, once. */
	CHECK(RunAs<Commands::ShareMoneyApprove>(2, id).GetErrorMessage() == STR_ERROR_SHARES_NOT_YOUR_OFFER);
	CHECK(RunAs<Commands::ShareMoneyApprove>(0, id).GetErrorMessage() == STR_ERROR_SHARES_NOT_YOUR_OFFER);
	REQUIRE(RunAs<Commands::ShareMoneyApprove>(1, id).Succeeded());
	CHECK(t[0]->money == 999000);
	CHECK(t[2]->money == 1001000);
	CHECK(_share_state.money_requests.empty());

	/* Without two thirds nothing happens, and a change of the holdings ends the request. */
	t[0]->shares.Move(t[1]->index, t[3]->index, 3400);
	REQUIRE(RunAs<Commands::ShareMoneyRequest>(0, t[2]->index, Money{1000}).Succeeded());
	const ShareOfferID second = _share_state.money_requests[0].id;
	REQUIRE(RunAs<Commands::ShareMoneyApprove>(1, second).Succeeded());
	CHECK(t[0]->money == 1000000 - 1000);
	CHECK(RunAs<Commands::ShareMoneyApprove>(1, second).GetErrorMessage() == STR_ERROR_SHARES_NOT_YOUR_OFFER);
	REQUIRE(Trade(1, 2, 0, 1, 0).Succeeded());
	CHECK(_share_state.money_requests.empty());

	/* Withdrawing. */
	REQUIRE(RunAs<Commands::ShareMoneyRequest>(0, t[2]->index, Money{1000}).Succeeded());
	REQUIRE(RunAs<Commands::ShareMoneyRequest>(0, t[2]->index, Money{0}).Succeeded());
	CHECK(_share_state.money_requests.empty());

	/* Nobody needs to ask with two thirds of the own shares. */
	CHECK(RunAs<Commands::ShareMoneyRequest>(1, t[2]->index, Money{1000}).GetErrorMessage() == STR_ERROR_SHARES_NO_VOTE_NEEDED);
}

TEST_CASE("Shares - money leaving a public company pays the market its part", "[shares]")
{
	{
		ShareTestCompanies t(4);
		_share_state.market_cash = 0;
		/* The market holds 30% of company 0, which therefore still decides alone. */
		t[0]->shares.Move(t[0]->index, SHARE_HOLDER_MARKET, 3000);
		CHECK(CanPayOutShareFunds(t[0]->index));
		CHECK(GetShareMarketClaim(t[0]->index) == SHARE_CLAIM_UNITS / 10 * 3);

		_current_company = t[0]->index;
		const CommandCost cost = Command<Commands::GiveMoney>::Do(DoCommandFlag::Execute, Money{700}, t[1]->index);
		REQUIRE(cost.Succeeded());
		CHECK(cost.GetCost() == 1000);
		CHECK(_share_state.market_cash == 300);
		CHECK(t[1]->money == 1000700);

		/* Companies held by a public company belong to its market as well. */
		t[1]->shares.Move(t[1]->index, t[0]->index, SHARES_INITIAL);
		t[2]->shares.Move(t[2]->index, t[0]->index, 5000);
		CHECK(GetShareMarketClaim(t[1]->index) == GetShareMarketClaim(t[0]->index));
		CHECK(GetShareMarketClaim(t[2]->index) == SHARE_CLAIM_UNITS / 100 * 15);
		/* Putting money into a wholly owned subsidiary takes nothing from the market, nor does money going towards it. */
		CHECK(GetShareTransferPayment(t[0]->index, t[1]->index, 700) == Money{0});
		CHECK(GetShareTransferPayment(t[1]->index, t[0]->index, 700) == Money{0});
		CHECK(GetShareTransferPayment(t[3]->index, t[0]->index, 700) == Money{0});
		/* Out of the group it does. */
		CHECK(GetShareTransferPayment(t[1]->index, t[3]->index, 700) == Money{300});
		/* To a company of which the market owns less, the difference counts. */
		CHECK(GetShareTransferPayment(t[0]->index, t[2]->index, 700) == Money{150});
		/* Nothing can make up for money which is all the market's. */
		CHECK_FALSE(GetShareMarketPayment(700, SHARE_CLAIM_UNITS, 0).has_value());
		CHECK(GetShareMarketPayment(700, SHARE_CLAIM_UNITS, SHARE_CLAIM_UNITS) == Money{0});
	}

	/* Holdings in a circle: each of two companies holds half of the other, the market the rest of one. */
	ShareTestCompanies u(2);
	u[0]->shares.Move(u[0]->index, u[1]->index, 5000);
	u[0]->shares.Move(u[0]->index, SHARE_HOLDER_MARKET, 5000);
	u[1]->shares.Move(u[1]->index, u[0]->index, 5000);
	CHECK(GetShareMarketClaim(u[0]->index) >= SHARE_CLAIM_UNITS / 3 * 2 - 10);
	CHECK(GetShareMarketClaim(u[0]->index) <= SHARE_CLAIM_UNITS / 3 * 2 + 10);
}

TEST_CASE("Shares - two thirds of the shares which companies hold decide about money", "[shares]")
{
	ShareTestCompanies t(3);
	_share_state.market_cash = 0;
	/* The market holds 60%. Of the other 4000 shares company 0 itself has 2000, company 1 the rest. */
	t[0]->shares.Move(t[0]->index, SHARE_HOLDER_MARKET, 6000);
	t[0]->shares.Move(t[0]->index, t[1]->index, 2000);
	CHECK_FALSE(CanPayOutShareFunds(t[0]->index));
	REQUIRE(RunAs<Commands::ShareMoneyRequest>(0, t[2]->index, Money{1000}).Succeeded());
	CHECK(t[2]->money == 1000000);
	REQUIRE(RunAs<Commands::ShareMoneyApprove>(1, _share_state.money_requests[0].id).Succeeded());
	CHECK(t[2]->money == 1001000);
	CHECK(t[0]->money == 1000000 - 2500);
	CHECK(_share_state.market_cash == 1500);

	/* The market has no say, but the request must be affordable with its part. */
	CHECK(RunAs<Commands::ShareMoneyRequest>(0, t[2]->index, Money{500000}).GetErrorMessage() == STR_ERROR_INSUFFICIENT_FUNDS);
	t[0]->shares.Reset(SHARE_HOLDER_MARKET);
	CHECK_FALSE(IsShareMoneyVotePassed({1, t[0]->index, t[2]->index, 1, {}}));
	CHECK(RunAs<Commands::ShareMoneyRequest>(0, t[2]->index, Money{1}).Failed());
}

TEST_CASE("Shares - players of a parent and money of a subsidiary", "[shares]")
{
	ShareTestCompanies t(4);
	/* 0 holds 70% of company 1, the rest is held by 3. 0 holds 60% of company 2. */
	t[1]->shares.Move(t[1]->index, t[0]->index, 7000);
	t[1]->shares.Move(t[1]->index, t[3]->index, 3000);
	t[2]->shares.Move(t[2]->index, t[0]->index, 6000);

	/* With two thirds the players of the parent may ask, and bring its vote along. */
	CHECK(IsShareParentPlayer(t[0]->index, t[1]->index));
	CHECK_FALSE(IsShareCommandRefused(Commands::ShareMoneyRequestAsParent, t[0]->index, t[1]->index));
	CHECK(IsShareCommandRefused(Commands::ShareMoneyRequest, t[0]->index, t[1]->index));
	CHECK(IsShareCommandRefused(Commands::ShareMoneyApprove, t[0]->index, t[1]->index));
	/* With less they may not ask at all. */
	t[2]->shares.Move(t[2]->index, t[3]->index, 4000);
	CHECK_FALSE(IsShareParentPlayer(t[0]->index, t[2]->index));
	CHECK(IsShareCommandRefused(Commands::ShareMoneyRequestAsParent, t[0]->index, t[2]->index));
	CHECK(IsShareCommandRefused(Commands::ShareMoneyRequest, t[0]->index, t[2]->index));
	/* Players of the company itself may ask, but not in the name of the parent. */
	CHECK_FALSE(IsShareCommandRefused(Commands::ShareMoneyRequest, t[1]->index, t[1]->index));
	CHECK(IsShareCommandRefused(Commands::ShareMoneyRequestAsParent, t[1]->index, t[1]->index));

	CHECK(RunAs<Commands::ShareMoneyRequestAsParent>(2, t[0]->index, Money{1000}).GetErrorMessage() == STR_ERROR_SHARES_NOT_PARENT);
	REQUIRE(RunAs<Commands::ShareMoneyRequestAsParent>(1, t[0]->index, Money{1000}).Succeeded());
	CHECK(t[0]->money == 1001000);
	CHECK(t[1]->money == 999000);
	/* A player of the company itself needs the parent's vote. */
	REQUIRE(RunAs<Commands::ShareMoneyRequest>(1, t[2]->index, Money{1000}).Succeeded());
	CHECK(t[2]->money == 1000000);
	REQUIRE(RunAs<Commands::ShareMoneyApprove>(0, _share_state.money_requests[0].id).Succeeded());
	CHECK(t[2]->money == 1001000);
}

TEST_CASE("Shares - large numbers of the price arithmetic", "[shares]")
{
	CHECK(MulDivShares(7, 3, 2, false) == 10);
	CHECK(MulDivShares(7, 3, 2, true) == 11);
	CHECK(MulDivShares(SHARE_MAX_VALUATION, int64_t{4000000000000000000}, int64_t{4000000000000000000}, true) == SHARE_MAX_VALUATION);
	CHECK(MulDivShares(SHARE_MAX_VALUATION, int64_t{3000000000000000000}, int64_t{4000000000000000000}, false) == SHARE_MAX_VALUATION / 4 * 3);
	CHECK(MulDivShares(INT64_MAX, INT64_MAX, 1, false) == INT64_MAX);
	/* All shares of the largest company. */
	CHECK(ShareMarketBuyCost(SHARE_MAX_VALUATION, SHARE_MAX_VALUATION / 2, SHARES_MAX_ISSUED, SHARES_MAX_ISSUED, SHARES_MAX_ISSUED) == Money{SHARE_MAX_VALUATION / 1000 * 1030});
}

TEST_CASE("Shares - the value of a held company includes its money and debts", "[shares]")
{
	ShareTestCompanies t(3);
	ShareTestAssets assets(t[2]);
	t[1]->money = 0;
	REQUIRE(Trade(2, 1, 2, SHARES_INITIAL, 0).Succeeded());

	t[2]->money = 0;
	t[2]->current_loan = 0;
	CHECK(CalculateCompanyValue(t[1]) == 1000);
	/* Borrowed money which was spent. */
	t[2]->current_loan = 600;
	CHECK(CalculateCompanyValue(t[1]) == 400);
	/* Money counts as far as it is not borrowed, so founding a subsidiary does not lower the value of the parent. */
	t[2]->money = 5000;
	CHECK(CalculateCompanyValue(t[1]) == 5400);
	t[2]->current_loan = 100000;
	CHECK(CalculateCompanyValue(t[1]) == 1);
}

TEST_CASE("Shares - only the issuer of a private company can reject offers of others", "[shares]")
{
	ShareTestMarket t(3);
	REQUIRE(Trade(0, 1, 0, 1000, 0).Succeeded());

	REQUIRE(RunAs<Commands::ShareOfferCreate>(1, CompanyID(2), CompanyID(0), uint32_t{100}, Money{0}).Succeeded());
	CHECK(RunAs<Commands::ShareOfferRespond>(0, _share_state.offers.back().id, ShareOfferAction::Reject).Succeeded());
	CHECK(_share_state.offers.empty());

	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1000}, Money{0}).Succeeded());
	REQUIRE(RunAs<Commands::ShareOfferCreate>(1, CompanyID(2), CompanyID(0), uint32_t{100}, Money{0}).Succeeded());
	const ShareOfferID id = _share_state.offers.back().id;
	CHECK(RunAs<Commands::ShareOfferRespond>(0, id, ShareOfferAction::Reject).GetErrorMessage() == STR_ERROR_SHARES_NOT_YOUR_OFFER);
	CHECK(RunAs<Commands::ShareOfferRespond>(2, id, ShareOfferAction::Accept).Succeeded());
}

TEST_CASE("Shares - a parent's players may join the companies below it", "[shares]")
{
	ShareTestCompanies t(3);
	t[1]->shares.Move(t[1]->index, t[0]->index, 6000);
	t[2]->shares.Move(t[2]->index, t[1]->index, SHARES_INITIAL);

	CHECK(IsInShareGroup(t[0]->index, t[1]->index));
	CHECK(IsInShareGroup(t[0]->index, t[2]->index));
	CHECK_FALSE(IsInShareGroup(t[1]->index, t[0]->index));
	CHECK_FALSE(CanPayOutShareFunds(t[1]->index));
	/* Wholly owned by a company which itself has other shareholders. */
	CHECK_FALSE(CanPayOutShareFunds(t[2]->index));

	_current_company = t[1]->index;
	CHECK(Command<Commands::GiveMoney>::Do(DoCommandFlags{}, 1000, t[0]->index).Failed());
	_current_company = t[2]->index;
	CHECK(Command<Commands::GiveMoney>::Do(DoCommandFlags{}, 1000, t[0]->index).Failed());
	t[1]->shares.Move(t[0]->index, t[0]->index, 0);
	t[1]->shares.Move(t[1]->index, t[0]->index, 4000);
	CHECK(Command<Commands::GiveMoney>::Do(DoCommandFlags{}, 1000, t[0]->index).Succeeded());

	_settings_game.economy.allow_shares = false;
	CHECK_FALSE(IsInShareGroup(t[0]->index, t[1]->index));
}

TEST_CASE("Shares - broken savegame data is dropped", "[shares]")
{
	ShareTestCompanies t(3);
	/* Company 0 and 1 own the majority of each other. */
	t[0]->shares.Move(t[0]->index, t[1]->index, 6000);
	t[1]->shares.Move(t[1]->index, t[0]->index, 7000);
	t[2]->shares.Move(t[2]->index, t[0]->index, 5001);
	t[2]->dividend_rate = 200;
	t[2]->share_mood = -100000;
	_share_state.market_cash = -100;

	const CompanyID a{0}, b{1};
	_share_state.offers.push_back({1, a, b, a, 0, 1, false});
	_share_state.offers.push_back({2, a, b, a, 10001, 1, false});
	_share_state.offers.push_back({3, a, b, a, 1, -1, false});
	_share_state.offers.push_back({4, a, a, a, 1, 1, false});
	_share_state.offers.push_back({5, a, b, a, 1, 1, false});
	_share_state.tenders.push_back({6, a, b, 100, true, 0, 0});
	_share_state.tenders.push_back({7, a, b, 100, true, 4, 0});
	_share_state.tenders.push_back({8, a, b, 100, true, 1, 10001});
	_share_state.tenders.push_back({9, a, b, 100, true, 1, 10000});
	_share_state.money_requests.push_back({10, a, a, 1, {}});
	_share_state.money_requests.push_back({11, a, b, 0, {}});
	_share_state.money_requests.push_back({12, a, b, 1, {b, CompanyID(100)}});

	AfterLoadShares();
	t.CheckTotals();
	CHECK((GetParentCompany(a) == CompanyID::Invalid() || GetParentCompany(b) == CompanyID::Invalid()));
	/* The chain below the circle is kept. */
	CHECK(GetParentCompany(t[2]->index) == a);
	CHECK(t[2]->dividend_rate == 0);
	CHECK(t[2]->share_mood == -1000);
	CHECK(_share_state.market_cash == 0);
	REQUIRE(_share_state.offers.size() == 1);
	CHECK(_share_state.offers[0].id == 5);
	REQUIRE(_share_state.tenders.size() == 1);
	CHECK(_share_state.tenders[0].id == 9);
	REQUIRE(_share_state.money_requests.size() == 1);
	CHECK(_share_state.money_requests[0].approved == std::vector<CompanyID>{b});
}

TEST_CASE("Shares - money needs two thirds of the own shares or a sole owner", "[shares]")
{
	ShareTestCompanies t(3);
	CHECK(CanPayOutShareFunds(t[0]->index));

	/* 6667 of 10000 shares are two thirds. */
	t[0]->shares.Move(t[0]->index, t[1]->index, 3333);
	CHECK(CanPayOutShareFunds(t[0]->index));
	t[0]->shares.Move(t[0]->index, t[1]->index, 1);
	CHECK_FALSE(CanPayOutShareFunds(t[0]->index));
	/* Shares on the market do not count: 6666 of 9999 are two thirds. */
	t[0]->shares.Move(t[1]->index, SHARE_HOLDER_MARKET, 1);
	CHECK(CanPayOutShareFunds(t[0]->index));

	/* A sole owner decides alone, when it may do so with its own money. */
	t[0]->shares.Reset(t[1]->index);
	CHECK(CanPayOutShareFunds(t[0]->index));
	t[1]->shares.Move(t[1]->index, t[2]->index, 3334);
	CHECK_FALSE(CanPayOutShareFunds(t[0]->index));

	/* The market as the only holder does not count. */
	t[0]->shares.Reset(SHARE_HOLDER_MARKET);
	CHECK_FALSE(CanPayOutShareFunds(t[0]->index));
	_current_company = t[0]->index;
	CHECK(Command<Commands::GiveMoney>::Do(DoCommandFlags{}, 1000, t[1]->index).GetErrorMessage() == STR_ERROR_SHARES_SUBSIDIARY_MONEY);

	_settings_game.economy.allow_shares = false;
	CHECK(CanPayOutShareFunds(t[0]->index));
}

TEST_CASE("Shares - a company with other owners cannot give a subsidiary away", "[shares]")
{
	ShareTestCompanies t(3);
	/* Company 1 is owned by company 0, of whose shares another company holds more than a third. */
	t[0]->shares.Move(t[0]->index, t[2]->index, 4000);
	t[1]->shares.Move(t[1]->index, t[0]->index, SHARES_INITIAL);

	CHECK(RunAs<Commands::ShareOfferCreate>(0, t[2]->index, t[1]->index, uint32_t{SHARES_INITIAL}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_TOO_CHEAP);
	/* At book value the owners of company 0 lose nothing. */
	CHECK(RunAs<Commands::ShareOfferCreate>(0, t[2]->index, t[1]->index, uint32_t{SHARES_INITIAL}, Money{1000000}).Succeeded());
}

TEST_CASE("Shares - guests from a parent company", "[shares]")
{
	ShareTestCompanies t(3);
	t[1]->shares.Move(t[1]->index, t[0]->index, 6000);
	t[2]->shares.Move(t[2]->index, t[1]->index, SHARES_INITIAL);

	CHECK(IsRestrictedShareGuest(t[0]->index, t[1]->index));
	/* Wholly owned by the company in between, but not all the way up. */
	CHECK(IsRestrictedShareGuest(t[0]->index, t[2]->index));
	CHECK_FALSE(IsRestrictedShareGuest(t[1]->index, t[2]->index));
	/* A player of the company itself is not a guest, nor is a stranger who came with the password. */
	CHECK_FALSE(IsRestrictedShareGuest(t[1]->index, t[1]->index));
	CHECK_FALSE(IsRestrictedShareGuest(t[2]->index, t[0]->index));

	t[1]->shares.Move(t[1]->index, t[0]->index, 4000);
	CHECK_FALSE(IsRestrictedShareGuest(t[0]->index, t[1]->index));
	CHECK_FALSE(IsRestrictedShareGuest(t[0]->index, t[2]->index));

	CHECK(IsShareGuestForbiddenCommand(Commands::RenameCompany));
	CHECK(IsShareGuestForbiddenCommand(Commands::SharePublish));
	CHECK_FALSE(IsShareGuestForbiddenCommand(Commands::ShareSetDividend));
	CHECK_FALSE(IsShareGuestForbiddenCommand(Commands::IncreaseLoan));
}

TEST_CASE("Shares - removing players needs every share", "[shares]")
{
	ShareTestCompanies t(3);
	t[1]->shares.Move(t[1]->index, t[0]->index, 9999);

	CHECK(RunAs<Commands::ShareEvict>(0, t[1]->index).GetErrorMessage() == STR_ERROR_SHARES_NO_CONTROL);
	CHECK(RunAs<Commands::ShareEvict>(0, t[0]->index).GetErrorMessage() == STR_ERROR_SHARES_NO_CONTROL);
	CHECK(RunAs<Commands::ShareEvict>(1, t[0]->index).GetErrorMessage() == STR_ERROR_SHARES_NO_CONTROL);
	t[1]->shares.Move(t[1]->index, t[0]->index, 1);
	CHECK(RunAs<Commands::ShareEvict>(0, t[1]->index).Succeeded());
}

TEST_CASE("Shares - founding a subsidiary", "[shares]")
{
	ShareTestCompanies t(1);
	t[0]->money = 500000;
	t[0]->current_loan = 100000;

	_current_company = t[0]->index;
	CHECK(Command<Commands::ShareFoundSubsidiary>::Do(DoCommandFlags{}, Money{400001}).GetErrorMessage() == STR_ERROR_SHARES_OWN_FUNDS);
	CHECK(Command<Commands::ShareFoundSubsidiary>::Do(DoCommandFlags{}, Money{0}).Failed());

	/* Only estimated, starting a company needs a loaded language. */
	const CommandCost res = Command<Commands::ShareFoundSubsidiary>::Do(DoCommandFlags{}, Money{400000});
	REQUIRE(res.Succeeded());
	CHECK(res.GetCost() == 400000);
	CHECK(Company::GetNumItems() == 1);
}

TEST_CASE("Shares - an offering company which got other owners buys nothing more", "[shares]")
{
	ShareTestMarket t(2);
	REQUIRE(RunAs<Commands::SharePublish>(1, uint32_t{4000}, Money{0}).Succeeded());
	const ShareTender tender{1, t[0]->index, t[1]->index, 1000, false, SHARE_TENDER_MONTHS, 4000};
	CHECK(PlanTenderSettlement(tender, 10000000).market_shares == 4000);
	t[0]->shares.Move(t[0]->index, t[1]->index, 4000);
	CHECK(PlanTenderSettlement(tender, 10000000).market_shares == 0);
}

TEST_CASE("Shares - no sequence of actions takes money from the market in companies with money only", "[shares]")
{
	/* The market has its money and its part of the money of every company. With money only, nothing of this moves a
	 * price but the money itself, so no action of the companies may make the market poorer. */
	double worst = 0;
	std::string worst_action;
	uint done = 0;
	double worst_run = 0;
	uint32_t worst_run_seed = 0;
	for (uint32_t seed = 1; seed <= 6000; seed++) {
		ShareTestMarket t(3);
		_share_state.market_cash = 1000000000000;
		for (Company *c : t.companies) {
			c->share_history.clear();
			c->num_valid_stat_ent = 0;
			c->dividend_rate = 0;
			c->dividend_paid = 0;
			c->money = 10000000;
		}

		uint64_t state = seed * UINT64_C(0x9E3779B97F4A7C15);
		auto rnd = [&state](uint32_t range) {
			state ^= state << 13;
			state ^= state >> 7;
			state ^= state << 17;
			return static_cast<uint32_t>((state >> 16) % range);
		};
		auto wealth = [&t]() {
			double sum = static_cast<double>(static_cast<int64_t>(_share_state.market_cash));
			for (Company *c : t.companies) sum += static_cast<double>(static_cast<int64_t>(c->money)) * GetShareMarketClaim(c->index) / SHARE_CLAIM_UNITS;
			return sum;
		};

		const Money total = t.AllMoney();
		const double start = wealth();
		std::string log;
		for (uint step = 0; step < 40; step++) {
			const uint actor = rnd(3);
			const uint other = (actor + 1 + rnd(2)) % 3;
			const uint target = rnd(3);
			const uint32_t counts[] = {1, 100, 1000, 3000, 5000, 7000, 10000, 30000};
			uint32_t shares = counts[rnd(8)];
			const Company *c = t[target];
			const int64_t per_share = std::max<int64_t>(static_cast<int64_t>(GetShareValuation(c)) / c->shares.Issued(), 1);
			const int64_t factors[] = {0, 50, 100, 101, 150, 300};
			const int64_t price = per_share * factors[rnd(6)] / 100;

			/* A company with no money is at the lowest valuation, which gives a little for nothing. */
			if (std::ranges::any_of(t.companies, [](const Company *company) { return company->money < 100000; })) break;

			const double before = wealth();
			const uint action = rnd(9);
			bool success = false;
			std::string what = std::to_string(action) + ": " + std::to_string(actor) + ">" + std::to_string(target) + " x" + std::to_string(shares) + " @" + std::to_string(price);
			switch (action) {
				case 0:
				case 1: {
					const uint32_t available = action == 0 ? c->shares.Get(SHARE_HOLDER_MARKET) : c->shares.Get(t[actor]->index);
					if (available == 0) break;
					shares = std::min(shares, available);
					success = MarketTrade(actor, target, action == 0, shares).Succeeded();
					break;
				}
				case 2: {
					_current_company = t[actor]->index;
					const Money amount = std::max<Money>(t[actor]->money - 100000, 0) / (1 + rnd(8));
					success = amount > 0 && Command<Commands::GiveMoney>::Do(DoCommandFlag::Execute, amount, t[other]->index).Succeeded();
					what += " give " + std::to_string(static_cast<int64_t>(amount)) + " to " + std::to_string(other);
					break;
				}
				case 3:
					success = RunAs<Commands::SharePublish>(actor, shares, Money{0}).Succeeded();
					break;
				case 4: {
					if (t[actor]->shares.Issued() > 1000000) break;
					const CompanyID parent = GetParentCompany(t[actor]->index);
					if (parent != CompanyID::Invalid()) RunAs<Commands::ShareIssueApprove>(parent.base(), t[actor]->index, shares);
					success = RunAs<Commands::ShareIssue>(actor, shares, Money{0}).Succeeded();
					break;
				}
				case 5: {
					const uint32_t held = c->shares.Get(t[actor]->index);
					if (held == 0) break;
					shares = std::min(shares, held);
					success = Trade(actor, other, target, shares, Money{price * shares}).Succeeded();
					what += " offer to " + std::to_string(other);
					break;
				}
				case 6: {
					if (price == 0) break;
					success = RunAs<Commands::ShareTenderCreate>(actor, t[target]->index, Money{price}, rnd(2) == 0).Succeeded();
					if (success) {
						const ShareOfferID id = _share_state.tenders.back().id;
						for (uint holder = 0; holder < 3; holder++) {
							const uint32_t held = t[target]->shares.Get(t[holder]->index);
							if (holder == actor || held == 0 || rnd(2) != 0) continue;
							RunAs<Commands::ShareTenderRespond>(holder, id, ShareTenderAction::Accept, held);
						}
					}
					break;
				}
				case 7: {
					const Money amount = std::max<Money>(t[target]->money - 100000, 0) / (1 + rnd(8));
					if (amount <= 0 || target == other) break;
					const CompanyID parent = GetParentCompany(t[target]->index);
					_current_company = t[target]->index;
					if (parent != CompanyID::Invalid() && IsShareParentPlayer(parent, t[target]->index) && rnd(2) == 0) {
						success = RunAs<Commands::ShareMoneyRequestAsParent>(target, t[other]->index, amount).Succeeded();
					} else {
						success = RunAs<Commands::ShareMoneyRequest>(target, t[other]->index, amount).Succeeded();
					}
					what += " request " + std::to_string(static_cast<int64_t>(amount)) + " to " + std::to_string(other);
					break;
				}
				default:
					if (!_share_state.money_requests.empty()) {
						success = RunAs<Commands::ShareMoneyApprove>(actor, _share_state.money_requests[rnd(static_cast<uint32_t>(_share_state.money_requests.size()))].id).Succeeded();
					}
					break;
			}
			if (!success) continue;
			done++;
			log += what + "; ";
			t.CheckTotals();
			REQUIRE(t.AllMoney() == total);
			if (start - wealth() > worst_run) {
				worst_run = start - wealth();
				worst_run_seed = seed;
			}
			const double loss = before - wealth();
			if (loss > worst) {
				worst = loss;
				worst_action = "seed " + std::to_string(seed) + ": " + log;
			}
		}
	}
	WARN(done << " actions, the market lost at most " << worst << " by one of them. " << worst_action);
	WARN("over a whole sequence the market lost at most " << worst_run << " (seed " << worst_run_seed << ")");
	/* Rounding only. */
	CHECK(worst < 10);
	CHECK(worst_run < 10);
}
