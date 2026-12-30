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
#include "../network/network.h"
#include "../network/network_base.h"
#include "../network/network_func.h"
#include "../share_base.h"
#include "../share_cmd.h"
#include "../share_func.h"
#include "../economy_func.h"
#include "../core/random_func.hpp"
#include "../station_base.h"
#include "../ship.h"

#include <chrono>

#include "table/strings.h"

#include "../safeguards.h"

namespace {

/** A few companies with plenty of money, and share trading enabled. */
/** Lift the monthly limit of what the market takes; it is tested on its own, so that others can trade large blocks. */
static void LiftShareIntakeLimit(Company *c)
{
	c->share_intake = -(int64_t{1} << 40);
}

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
			LiftShareIntakeLimit(c);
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
	if (target != seller && target != buyer) RunAs<Commands::ShareOfferRespond>(target, id, ShareOfferAction::Approve, Money{INT64_MAX});
	return RunAs<Commands::ShareOfferRespond>(buyer, id, ShareOfferAction::Accept, Money{INT64_MAX});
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
	CHECK(RunAs<Commands::ShareOfferRespond>(2, id, ShareOfferAction::Accept, Money{INT64_MAX}).Failed());
	CHECK(RunAs<Commands::ShareOfferRespond>(1, id, ShareOfferAction::Accept, Money{INT64_MAX}).Succeeded());
	CHECK(t[0]->shares.Get(t[1]->index) == 3000);
	CHECK(t[0]->money == 1005000);
	CHECK(t[1]->money == 995000);
	CHECK(t.TotalMoney() == total);
	CHECK(_share_state.offers.empty());

	/* A private company has to approve transfers it takes no part in. */
	CHECK(RunAs<Commands::ShareOfferCreate>(1, CompanyID(2), CompanyID(0), uint32_t{1000}, Money{100}).Succeeded());
	const ShareOfferID second = _share_state.offers.back().id;
	CommandCost res = RunAs<Commands::ShareOfferRespond>(2, second, ShareOfferAction::Accept, Money{INT64_MAX});
	CHECK(res.GetErrorMessage() == STR_ERROR_SHARES_NEED_APPROVAL);
	CHECK(RunAs<Commands::ShareOfferRespond>(1, second, ShareOfferAction::Approve, Money{INT64_MAX}).Failed());
	CHECK(RunAs<Commands::ShareOfferRespond>(0, second, ShareOfferAction::Approve, Money{INT64_MAX}).Succeeded());
	CHECK(RunAs<Commands::ShareOfferRespond>(2, second, ShareOfferAction::Accept, Money{INT64_MAX}).Succeeded());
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
	CHECK(RunAs<Commands::ShareOfferRespond>(1, first, ShareOfferAction::Accept, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_SHARES_NOT_ENOUGH);

	CHECK(RunAs<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(0), uint32_t{100}, Money{2000000}).Succeeded());
	const ShareOfferID expensive = _share_state.offers.back().id;
	CHECK(RunAs<Commands::ShareOfferRespond>(1, expensive, ShareOfferAction::Accept, Money{INT64_MAX}).Failed());
	CHECK(t[1]->money == 1000000);
	CHECK(t[0]->shares.Get(t[1]->index) == 0);

	/* Rejecting and withdrawing. */
	CHECK(RunAs<Commands::ShareOfferRespond>(2, expensive, ShareOfferAction::Cancel, Money{INT64_MAX}).Failed());
	CHECK(RunAs<Commands::ShareOfferRespond>(1, expensive, ShareOfferAction::Reject, Money{INT64_MAX}).Succeeded());
	CHECK(RunAs<Commands::ShareOfferRespond>(0, first, ShareOfferAction::Cancel, Money{INT64_MAX}).Succeeded());
	CHECK(_share_state.offers.empty());

	/* Nobody can offer shares which are not theirs, and nothing works without the setting. */
	CHECK(RunAs<Commands::ShareOfferCreate>(1, CompanyID(2), CompanyID(0), uint32_t{1}, Money{0}).Failed());
	_settings_game.economy.allow_shares = false;
	CHECK(RunAs<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(0), uint32_t{1}, Money{0}).Failed());
}

TEST_CASE("Shares - majorities make parents and cycles are refused", "[shares]")
{
	ShareTestCompanies t(4);
	/* A company with other owners may not give shares away which are worth something, its own ones neither, so make
	 * these worth nothing. */
	for (Company *c : t.companies) c->money = 0;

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

TEST_CASE("Shares - valuation follows profit, money and property, not the dividend rate", "[shares]")
{
	ShareTestMarket t(1);
	t[0]->money = 0;
	CHECK(GetShareExpectedProfit(t[0]) == 250000);
	CHECK(GetShareValuation(t[0]) == 1000000);
	/* The rate changes the price only a little. */
	for (uint32_t rate : {0U, 35U, 100U}) {
		t[0]->dividend_paid = rate * SHARE_DIVIDEND_UNITS;
		CHECK(GetShareValuation(t[0]) == Money{980000 + (rate == 0 ? 0 : (rate == 35 ? 20000 : 40000))});
	}
	t[0]->dividend_paid = 35 * SHARE_DIVIDEND_UNITS;
	CHECK(CalculateShareValuation(-500, -500) == Money{SHARE_MIN_VALUATION});
	CHECK(CalculateShareValuation(1000000, 500000) == 4500000);
	CHECK(CalculateShareValuation(250000, 0) == 1000000);
	CHECK(CalculateShareValuation(INT64_MAX / 4, INT64_MAX / 4) == Money{SHARE_MAX_VALUATION});

	/* Money counts as it is, and loans are taken off, also from the earnings. */
	t[0]->money = 400000;
	CHECK(GetShareValuation(t[0]) == 1400000);
	t[0]->current_loan = 500000;
	CHECK(GetShareValuation(t[0]) == 900000);
	t[0]->money = 0;
	t[0]->current_loan = 0;

	/* Growth of the income over the year before raises the expected profit, at most to double. */
	t[0]->share_history.assign(SHARE_HISTORY_MONTHS, {10000, -5000, 0});
	CHECK(GetShareExpectedProfit(t[0]) == 60000);
	for (uint i = 0; i < 12; i++) t[0]->share_history[i].income = 15000;
	CHECK(GetShareExpectedProfit(t[0]) == 180000);
	CHECK(GetShareValuation(t[0]) == 180000 * 4);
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
	const uint32_t blocks[] = {1, 2, 7, 100, 2500, 5000};

	for (const Money v : {Money{10000}, Money{12345}, Money{1000000}, Money{987654321}, Money{SHARE_MAX_VALUATION}}) {
		const Money whole = v;
		for (int64_t momentum : {-5000, -1234, 0, 1234, 5000}) {
			for (uint32_t n : blocks) {
				/* Nobody trades at a better price than the value, whatever has been traded before. */
				const Money value = Money{static_cast<int64_t>(whole) / 10000 * n};
				CHECK(ShareMarketBuyCost(v, 10000, momentum, n) > value);
				CHECK(ShareMarketSellProceeds(v, 10000, momentum, n) <= Money{static_cast<int64_t>(value) + 10000});
				CHECK(ShareMarketBuyCost(v, 10000, momentum, n) > ShareMarketSellProceeds(v, 10000, momentum, n));
			}
			/* A share is never cheaper to buy the more has been bought. */
			CHECK(ShareMarketBuyCost(v, 10000, momentum, 1) <= ShareMarketBuyCost(v, 10000, momentum + 1, 1));
		}

		/* Splitting an order into small pieces does not help. */
		Money bought = 0;
		Money sold = 0;
		for (int i = 0; i < 200; i++) bought += ShareMarketBuyCost(v, 10000, i * 10, 10);
		for (int i = 0; i < 200; i++) sold += ShareMarketSellProceeds(v, 10000, -i * 10, 10);
		CHECK(bought >= ShareMarketBuyCost(v, 10000, 0, 2000));
		CHECK(sold <= ShareMarketSellProceeds(v, 10000, 0, 2000));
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
	/* Selling four tenths of the shares at once costs a fifth of their value on average, beside the spread. */
	const Money listing = GetShareSaleProceeds(t[0], CompanyID(0), 4000, SHARE_LISTING_DIVIDEND * SHARE_DIVIDEND_UNITS);
	const Money average = Money{static_cast<int64_t>(GetShareValuation(t[0], SHARE_LISTING_DIVIDEND * SHARE_DIVIDEND_UNITS)) * 4 / 10};
	CHECK(listing < average * 4 / 5);
	CHECK(listing > average * 7 / 10);
	CHECK(RunAs<Commands::SharePublish>(0, uint32_t{4000}, listing + 1).GetErrorMessage() == STR_ERROR_SHARES_PRICE_LIMIT);
	CHECK(RunAs<Commands::SharePublish>(0, uint32_t{4000}, listing).GetCost() == -listing);
	CHECK(t[0]->dividend_rate == SHARE_LISTING_DIVIDEND);
	CHECK(t[0]->money == 1000000 + listing);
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
	CHECK(RunAs<Commands::ShareOfferRespond>(2, _share_state.offers.back().id, ShareOfferAction::Accept, Money{INT64_MAX}).Succeeded());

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

	/* 1000000 for 10000 shares, a fifth more on average for buying 4000 of them, and the spread. */
	CHECK(ShareMinimumPrivatisationPrice(1000000, 10000, 0, 4000) == 124);
	CHECK(RunAs<Commands::ShareTenderCreate>(0, CompanyID(1), Money{100}, true).GetErrorMessage() == STR_ERROR_SHARES_PRICE_TOO_LOW);
	CHECK(RunAs<Commands::ShareTenderCreate>(2, CompanyID(1), Money{400}, true).GetErrorMessage() == STR_ERROR_SHARES_TENDER_FUNDS);

	const CommandCost created = RunAs<Commands::ShareTenderCreate>(0, CompanyID(1), Money{330}, true);
	REQUIRE(created.Succeeded());
	CHECK(created.GetCost() == 3000 * 330);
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

	/* 3300 + 4000 shares are more than two thirds, so the other company is bought out as well. The shares which the
	 * company keeps itself stay with it. */
	const CommandCost accepted = RunAs<Commands::ShareTenderRespond>(1, id, ShareTenderAction::Accept, uint32_t{4000});
	REQUIRE(accepted.Succeeded());
	CHECK(accepted.GetCost() == -4000 * 330);
	CHECK(t[1]->shares.Get(t[0]->index) == 8000);
	CHECK(t[1]->shares.Get(t[1]->index) == 2000);
	CHECK_FALSE(t[1]->shares_public);
	CHECK(_share_state.tenders.empty());
	CHECK(t[1]->money == issuer_money + 4000 * 330);
	CHECK(t[2]->money == holder_money + 1000 * 330);
	CHECK(t[0]->money == 3000000 - 8000 * 330);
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

	/* The market only sells what it would not sell for less: a little more than the first block costs gets part of
	 * them, as each block it has sold makes the next one dearer. */
	t[1]->share_momentum = 0; // Selling them would else let the market sell them back without moving the price.
	const Money price = GetShareBuyCost(t[1], 100) / 100 + Money{10};
	const CommandCost created = RunAs<Commands::ShareTenderCreate>(0, CompanyID(1), price, false);
	REQUIRE(created.Succeeded());
	const uint32_t bought = t[1]->shares.Get(t[0]->index);
	CHECK(bought > 0);
	CHECK(bought < 4000);
	CHECK(created.GetCost() == Money{int64_t{bought} * static_cast<int64_t>(price)});
	CHECK(GetShareBuyCost(t[1], 1) > price);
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
	CHECK(ShareMarketSharesForPrice(SHARE_MIN_VALUATION, 10000, 0, 1700, 2) == 1700);
	CHECK(ShareMarketSharesForPrice(SHARE_MIN_VALUATION, 10000, 0, 1700, 1) == 0);
	CHECK(ShareMarketSharesForPrice(SHARE_MIN_VALUATION, 10000, 0, 10000, 2) < 10000);
	CHECK(ShareMarketSharesForPrice(SHARE_MIN_VALUATION, 10000, 0, 10000, 3) == 10000);
	CHECK(ShareMinimumPrivatisationPrice(SHARE_MIN_VALUATION, 10000, 0, 0) == 2);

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

	/* The paid rate rises by 0 to 4 points each month, however far the target is, and falls by 2% of the difference. */
	CHECK(t[0]->dividend_paid == 35 * SHARE_DIVIDEND_UNITS);
	CHECK(StepShareDividend(350000, 100, 0) == 350000);
	CHECK(StepShareDividend(350000, 100, 4) == 390000);
	CHECK(StepShareDividend(350000, 100, 6) == 360000);
	CHECK(StepShareDividend(495000, 50, 4) == 500000);
	CHECK(StepShareDividend(500000, 0, 4) == 490000);
	CHECK(StepShareDividend(500000, 50, 4) == 500000);
	uint32_t points = 0;
	for (uint32_t random = 0; random < 5000; random++) points += (StepShareDividend(0, 100, random) - 0) / SHARE_DIVIDEND_UNITS;
	CHECK(points == 10000);
	uint32_t rate = 350000;
	for (uint32_t i = 0; i < 2000; i++) rate = StepShareDividend(rate, 50, i);
	CHECK(rate == 500000);
	for (uint32_t i = 0; i < 2000; i++) rate = StepShareDividend(rate, 0, i);
	CHECK(rate == 0);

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
	CHECK(RunAs<Commands::ShareOfferRespond>(1, offer, ShareOfferAction::Accept, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_SHARES_OWN_FUNDS);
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
	CHECK(RunAs<Commands::ShareOfferRespond>(1, _share_state.offers.back().id, ShareOfferAction::Accept, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_SHARES_OWN_FUNDS);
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
	CHECK(RunAs<Commands::ShareOfferRespond>(1, offer, ShareOfferAction::Accept, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_SHARES_NO_DIRECT_TRADE);
	CHECK(RunAs<Commands::ShareTenderRespond>(0, tender, ShareTenderAction::Accept, uint32_t{1}).GetErrorMessage() == STR_ERROR_SHARES_NO_DIRECT_TRADE);
	CHECK(t[0]->money == first);
	CHECK(t[1]->money == second);
	CHECK(RunAs<Commands::ShareOfferRespond>(0, offer, ShareOfferAction::Cancel, Money{INT64_MAX}).Succeeded());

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
	for (Company *c : Company::Iterate()) LiftShareIntakeLimit(c);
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
		t[0]->share_momentum = 0; // Long after going public.
		const Money before = GetShareValuation(t[1]);
		const Money paid = GetShareBuyCost(t[0], 3000);
		REQUIRE(MarketTrade(1, 0, true, 3000).Succeeded());
		/* Only the difference between buying and selling price and what the market asks on top of a purchase are lost,
		 * 3% and 3.5% at the listing dividend rate, the move of the price and the rounding. */
		CHECK(GetShareValuation(t[1]) <= before);
		/* Buying three tenths of the shares at once also pays for moving the price up, 15% on average. */
		CHECK(GetShareValuation(t[1]) >= before - Money{static_cast<int64_t>(paid) * 22 / 100 + 10});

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
	u[0]->share_momentum = 0;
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
	/* Long after all this, so that none of it moves the price any more. */
	t[0]->share_momentum = 0;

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
	/* The parent holds most of the company now, so it cannot give its own shares away. */
	CHECK(Trade(0, 2, 0, 1000, 0).GetErrorMessage() == STR_ERROR_SHARES_TOO_CHEAP);
	REQUIRE(Trade(0, 2, 0, 1000, GetShareHoldingValue(t[0], 1000)).Succeeded());
	const Money parent = t[1]->money;
	const Money stranger = t[2]->money;
	const Money quote = GetShareSaleProceeds(t[0], t[1]->index, 500);
	REQUIRE(MarketTrade(1, 0, false, 500).Succeeded());
	CHECK(t[1]->money - parent == quote);
	REQUIRE(MarketTrade(1, 0, true, 500).Succeeded());
	const Money again = GetShareSaleProceeds(t[0], t[2]->index, 500);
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
	t[0]->share_momentum = 0;
	const Money price = GetSharePrice(t[0], 1000);
	const CommandCost issued = RunAs<Commands::ShareIssue>(0, uint32_t{5000}, Money{0});
	REQUIRE(issued.Succeeded());
	CHECK(t[0]->shares.Issued() == 15000);
	CHECK(t[0]->shares.Get(SHARE_HOLDER_MARKET) == 6000);
	CHECK(t[0]->money == money - issued.GetCost());
	CHECK(t.AllMoney() == total);
	/* The holders own a smaller part, of a company with more money: a share is worth what it was. */
	CHECK(t[0]->shares.Get(t[1]->index) == 1000);
	CHECK(GetSharePrice(t[0], 1000) >= price - price / 100);
	CHECK(GetSharePrice(t[0], 1000) <= price + price / 100);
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

TEST_CASE("Shares - new shares for the company itself or for its parent", "[shares]")
{
	ShareTestMarket t(3);
	const Money total = t.AllMoney();

	/* A private company on its own: no money moves. */
	const Money money = t[2]->money;
	REQUIRE(RunAs<Commands::ShareAllot>(2, CompanyID(2), uint32_t{500}, Money{0}).Succeeded());
	CHECK(t[2]->shares.Get(t[2]->index) == 10500);
	CHECK(t[2]->money == money);
	CHECK(RunAs<Commands::ShareAllot>(0, CompanyID(2), uint32_t{100}, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_SHARES_NOT_PARENT);

	/* A wholly owned subsidiary of company 1 has nothing to sell. */
	REQUIRE(Trade(0, 1, 0, 10000, 0).Succeeded());
	CHECK(RunAs<Commands::SharePublish>(0, uint32_t{1}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_NOT_ENOUGH);
	CHECK(RunAs<Commands::ShareAllot>(0, CompanyID(0), uint32_t{500}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_ISSUE_APPROVAL);
	REQUIRE(RunAs<Commands::ShareIssueApprove>(1, CompanyID(0), uint32_t{20000}).Succeeded());
	CHECK(RunAs<Commands::ShareAllot>(0, CompanyID(0), uint32_t{10000}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_ALLOT_CONTROL);
	REQUIRE(RunAs<Commands::ShareAllot>(0, CompanyID(0), uint32_t{500}, Money{0}).Succeeded());
	CHECK(t[0]->share_issue_approved == 19500);
	CHECK(t[0]->shares.Get(t[0]->index) == 500);
	CHECK(GetParentCompany(t[0]->index) == t[1]->index);
	/* Shares issued with the agreement of the parent leave it the full say, unlike shares the company bought back. */
	CHECK(HasFullShareControl(t[1]->index, t[0]->index));
	CHECK(IsShareParentPlayer(t[1]->index, t[0]->index));
	CHECK(CanPayOutShareFunds(t[0]->index));
	t[0]->shares.Move(t[1]->index, t[0]->index, 1);
	CHECK_FALSE(HasFullShareControl(t[1]->index, t[0]->index));
	CHECK_FALSE(IsShareParentPlayer(t[1]->index, t[0]->index));
	CHECK_FALSE(CanPayOutShareFunds(t[0]->index));
	t[0]->shares.Move(t[0]->index, t[1]->index, 1);

	/* The parent buys new shares, and the money goes into the subsidiary. */
	const Money parent_money = t[1]->money;
	const Money child_money = t[0]->money;
	CHECK(RunAs<Commands::ShareAllot>(1, CompanyID(0), uint32_t{1000}, Money{1}).GetErrorMessage() == STR_ERROR_SHARES_PRICE_LIMIT);
	const CommandCost bought = RunAs<Commands::ShareAllot>(1, CompanyID(0), uint32_t{1000}, Money{INT64_MAX});
	REQUIRE(bought.Succeeded());
	CHECK(bought.GetCost() > 0);
	CHECK(t[1]->money == parent_money - bought.GetCost());
	CHECK(t[0]->money == child_money + bought.GetCost());
	CHECK(t[0]->shares.Get(t[1]->index) == 11000);
	CHECK(t.AllMoney() == total);

	/* It can go public with its own shares now. Then others hold shares, which ends the other way of issuing. */
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{500}, Money{0}).Succeeded());
	CHECK(t[0]->shares.Get(SHARE_HOLDER_MARKET) == 500);
	/* What has been sold is not agreed to any more when it comes back. */
	CHECK(t[0]->share_own_allotted == 0);
	CHECK_FALSE(HasFullShareControl(t[1]->index, t[0]->index));
	CHECK(RunAs<Commands::ShareAllot>(0, CompanyID(0), uint32_t{1}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_ALLOT_HOLDERS);
	CHECK(IsShareGuestForbiddenCommand(Commands::ShareAllot));
	CHECK(t.AllMoney() == total);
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
			<< static_cast<int64_t>(CalculateShareValuation(720000, 0)));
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
				const Money proceeds = GetShareSaleProceeds(t[0], t[1]->index, 1000);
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
	CHECK(ShareMarketBuyCost(SHARE_MAX_VALUATION, SHARES_MAX_ISSUED, -int64_t{SHARES_MAX_ISSUED / 2}, SHARES_MAX_ISSUED) == Money{SHARE_MAX_VALUATION / 8 * 9 / 1000 * 1030});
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
	CHECK(RunAs<Commands::ShareOfferRespond>(0, _share_state.offers.back().id, ShareOfferAction::Reject, Money{INT64_MAX}).Succeeded());
	CHECK(_share_state.offers.empty());

	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1000}, Money{0}).Succeeded());
	REQUIRE(RunAs<Commands::ShareOfferCreate>(1, CompanyID(2), CompanyID(0), uint32_t{100}, Money{0}).Succeeded());
	const ShareOfferID id = _share_state.offers.back().id;
	CHECK(RunAs<Commands::ShareOfferRespond>(0, id, ShareOfferAction::Reject, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_SHARES_NOT_YOUR_OFFER);
	CHECK(RunAs<Commands::ShareOfferRespond>(2, id, ShareOfferAction::Accept, Money{INT64_MAX}).Succeeded());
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
	/* An agreement counts only from a company which holds shares of the sender. */
	CHECK(_share_state.money_requests[0].approved == (t[0]->shares.Get(b) != 0 ? std::vector<CompanyID>{b} : std::vector<CompanyID>{}));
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

TEST_CASE("Shares - client list shows the home company independently of restrictions", "[shares]")
{
	ShareTestCompanies t(4);
	const CompanyID parent(0), child(1), grandchild(2), other(3);
	REQUIRE(t[1]->shares.Move(child, parent, SHARES_INITIAL));
	REQUIRE(t[2]->shares.Move(grandchild, child, 6000));

	AutoRestoreBackup<bool> network(_networking, true);
	AutoRestoreBackup<ClientID> own(_network_own_client_id, ClientID::Server);
	NetworkClientInfo *ci = NetworkClientInfo::Create(ClientID::Server);
	auto move = [&](CompanyID destination) {
		ci->UpdateShareHome(destination);
		ci->client_playas = destination;
	};
	move(child);
	CHECK_FALSE(ci->IsVisitingSubsidiary());
	CHECK(GetShareHome() == child);
	move(parent);
	move(child);
	CHECK_FALSE(IsRestrictedShareGuest(GetShareHome(), child));
	CHECK(ci->IsVisitingSubsidiary());
	move(COMPANY_SPECTATOR);
	CHECK_FALSE(ci->IsVisitingSubsidiary());
	CHECK(GetShareHome() == parent);
	move(grandchild);
	CHECK(GetShareHome() == parent);
	CHECK(ci->IsVisitingSubsidiary());
	CHECK(IsRestrictedShareGuest(GetShareHome(), grandchild));

	/* A late joiner receives just the two company IDs, without the server's flags. */
	NetworkClientInfo *copy = NetworkClientInfo::Create();
	copy->client_playas = ci->client_playas;
	copy->share_home = ci->share_home;
	CHECK(copy->IsVisitingSubsidiary());
	REQUIRE(t[2]->shares.Move(child, grandchild, 6000));
	CHECK_FALSE(copy->IsVisitingSubsidiary());
	move(ci->share_home);
	CHECK_FALSE(ci->IsVisitingSubsidiary());
	move(other);
	CHECK(GetShareHome() == other);
	CHECK_FALSE(ci->IsVisitingSubsidiary());
	move(parent);
	move(child);
	/* Joining by one's own right moves the home, also inside the group. */
	move(parent);
	ci->UpdateShareHome(child, true);
	ci->client_playas = child;
	CHECK(GetShareHome() == child);
	CHECK_FALSE(ci->IsVisitingSubsidiary());
	move(parent);
	CHECK(GetShareHome() == parent);
	move(child);
	CHECK(ci->IsVisitingSubsidiary());
	ci->UpdateShareHome(child, true); // Becoming a player of the visited company.
	CHECK_FALSE(ci->IsVisitingSubsidiary());
	move(parent);
	move(child);
	ci->share_home = CompanyID::Invalid(); // Evicted, or the parent was removed.
	move(COMPANY_SPECTATOR);
	CHECK(ci->share_home == CompanyID::Invalid());
	CHECK_FALSE(ci->IsVisitingSubsidiary());
	_networkclientinfo_pool.CleanPool();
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
	/* The market has its money and its part of what every company is worth. That is its money, and in every other game
	 * its earnings less its loan as well. Nothing moves a price but the money itself, so no action of the companies may
	 * make the market poorer. */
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
		/* In every other game the companies earn money, and two of them owe: one a little less than it has, one more. */
		const bool indebted = seed % 2 == 0;
		const int64_t earnings = indebted ? 1000000 : 0;
		if (indebted) {
			/* At the dividend rate of going public, which else would change the earnings on the way; none is paid here. */
			for (Company *c : t.companies) SetValuationMillion(c);
			t[1]->current_loan = 9500000;
			t[2]->current_loan = 10800000;
		}

		uint64_t state = seed * UINT64_C(0x9E3779B97F4A7C15);
		auto rnd = [&state](uint32_t range) {
			state ^= state << 13;
			state ^= state >> 7;
			state ^= state << 17;
			return static_cast<uint32_t>((state >> 16) % range);
		};
		auto wealth = [&t, earnings]() {
			double sum = static_cast<double>(static_cast<int64_t>(_share_state.market_cash));
			for (Company *c : t.companies) sum += static_cast<double>(static_cast<int64_t>(c->money - c->current_loan) + earnings) * GetShareMarketClaim(c->index) / SHARE_CLAIM_UNITS;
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
			const uint action = rnd(11);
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
					const ShareOfferID id = GetNextShareID();
					success = RunAs<Commands::ShareTenderCreate>(actor, t[target]->index, Money{price}, rnd(2) == 0).Succeeded();
					/* A forced purchase at once ends the offer again. */
					if (success && std::ranges::find(_share_state.tenders, id, &ShareTender::id) != _share_state.tenders.end()) {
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
				case 9:
					/* A month passes: what was traded moves the prices less. */
					for (Company *company : t.companies) company->share_momentum /= 2;
					success = true;
					break;
				case 10: {
					/* New shares for the company itself, or for its parent. */
					if (t[target]->shares.Issued() > 1000000) break;
					const CompanyID parent = GetParentCompany(t[target]->index);
					if (parent != CompanyID::Invalid()) RunAs<Commands::ShareIssueApprove>(parent.base(), t[target]->index, shares);
					const uint by = parent != CompanyID::Invalid() && rnd(2) == 0 ? parent.base() : target;
					success = RunAs<Commands::ShareAllot>(by, t[target]->index, shares, Money{INT64_MAX}).Succeeded();
					what += " allot by " + std::to_string(by);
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

/** Companies with money only, so that only money and the shares held make up any value. */
struct ShareTestMoney : ShareTestCompanies {
	ShareTestMoney(uint count) : ShareTestCompanies(count)
	{
		_settings_game.economy.share_speculation = false;
		_settings_game.economy.min_years_for_shares = 0;
		_economy.fluct = 100;
		_share_state.market_cash = 1000000000000;
	}

	/** Hand the shares of a company around, without any payment or check. */
	void Give(uint target, uint holder, uint32_t shares)
	{
		Company *c = this->companies[target];
		REQUIRE(c->shares.Move(c->index, holder == UINT_MAX ? SHARE_HOLDER_MARKET : CompanyID(holder), shares));
	}

	/** What the market has: its money, and its part of the money of the companies. */
	double MarketWealth() const
	{
		double sum = static_cast<double>(static_cast<int64_t>(_share_state.market_cash));
		for (const Company *c : this->companies) sum += static_cast<double>(static_cast<int64_t>(c->money)) * GetShareMarketClaim(c->index) / SHARE_CLAIM_UNITS;
		return sum;
	}
};

TEST_CASE("Shares - a circle of holdings is worked out exactly", "[shares]")
{
	ShareTestMoney t(3);
	/* Every company keeps one share, one is on the market, and the other two companies hold 4999 each. */
	for (uint i = 0; i < 3; i++) {
		t.Give(i, (i + 1) % 3, 4999);
		t.Give(i, (i + 2) % 3, 4999);
		t.Give(i, UINT_MAX, 1);
	}
	/* V = 1000000 + 0.9998 V, and the part of the market p = 0.0001 + 0.9998 p. */
	for (uint i = 0; i < 3; i++) {
		CHECK(std::abs(static_cast<int64_t>(GetShareHoldingValue(t[i], 10000)) - 5000000000) <= 10);
		CHECK(std::abs(static_cast<int64_t>(GetShareValuation(t[i])) - 5000000000) <= 10);
		CHECK(std::abs(static_cast<int64_t>(GetShareMarketClaim(t[i]->index)) - SHARE_CLAIM_UNITS / 2) <= 1);
	}

	/* A debt larger than all a company has counts as nothing, not below. */
	t[0]->current_loan = 100000000000;
	CHECK(GetShareHoldingValue(t[0], 10000) == 0);
	CHECK(GetShareValuation(t[0]) == Money{SHARE_MIN_VALUATION});
	CHECK(static_cast<int64_t>(GetShareHoldingValue(t[1], 10000)) > 1000000);
}

TEST_CASE("Shares - debts are set off against the shares held", "[shares]")
{
	ShareTestMoney t(2);
	t.Give(1, 0, 10000);
	t[0]->money = 0;
	t[0]->current_loan = 1000000;
	CHECK(GetShareValuation(t[0]) == Money{SHARE_MIN_VALUATION});
	t[0]->current_loan = 400000;
	CHECK(GetShareValuation(t[0]) == 600000);
}

TEST_CASE("Shares - long chains of holdings count in full", "[shares]")
{
	ShareTestMoney t(70);
	t.Give(0, UINT_MAX, 10000);
	for (uint i = 1; i < 70; i++) t.Give(i, i - 1, 10000);
	CHECK(GetShareMarketClaim(t[63]->index) == SHARE_CLAIM_UNITS);
	CHECK(GetShareMarketClaim(t[64]->index) == SHARE_CLAIM_UNITS);
	CHECK(GetShareMarketClaim(t[69]->index) == SHARE_CLAIM_UNITS);
	CHECK(GetShareHoldingValue(t[0], 10000) == 70 * 1000000);
}

TEST_CASE("Shares - companies cannot come to hold all of each other", "[shares]")
{
	ShareTestMoney t(3);
	t.Give(0, 1, 5000);
	t.Give(0, 2, 5000);
	t.Give(1, 0, 5000);
	t.Give(1, 2, 5000);
	t.Give(2, 0, 5000);
	CHECK(IsShareStructureOpen());
	/* The last shares outside the circle of the three. */
	const Money price = GetShareHoldingValue(t[2], 5000);
	for (Company *c : t.companies) c->money = static_cast<int64_t>(price) + 1000000;
	CHECK(Trade(2, 1, 2, 5000, Money{INT64_MAX / 4}).Failed());
	CHECK_FALSE(CanReceiveShares(t[1]->index, t[2]->index, t[2]->index, 5000));
	CHECK(CanReceiveShares(t[1]->index, t[2]->index, t[2]->index, 4999));
	CHECK(IsShareStructureOpen());

	/* A loaded game which has such a circle gets the shares back. */
	t.Give(2, 1, 5000);
	CHECK_FALSE(IsShareStructureOpen());
	AfterLoadShares();
	CHECK(IsShareStructureOpen());
	t.CheckTotals();
}

TEST_CASE("Shares - selling what only a circle of holdings backs does not create money", "[shares]")
{
	ShareTestMoney t(3);
	t[0]->money = 100000;
	t[1]->money = 1;
	t[2]->money = 1;
	t.Give(1, 0, 10000);
	t.Give(2, 0, 10000);
	/* Handed over directly: by offers without a price, the second one is refused by now. */
	t.Give(0, 1, 5000);
	t.Give(0, 2, 4999);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1}, Money{0}).Succeeded());
	const double start = t.MarketWealth();

	REQUIRE(MarketTrade(1, 0, false, 5000).Succeeded());
	REQUIRE(MarketTrade(2, 0, false, 4999).Succeeded());
	const Money total = t.TotalMoney();
	WARN("review example: the three companies have " << static_cast<int64_t>(total) << " of 100002, the market gained " << t.MarketWealth() - start);
	CHECK(total < 400000);
	CHECK(t.MarketWealth() >= start - 10);
}

TEST_CASE("Shares - a company which may not give away money cannot give shares away", "[shares]")
{
	ShareTestMoney t(3);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1000}, Money{0}).Succeeded());
	t.Give(0, 1, 4000);
	REQUIRE_FALSE(CanPayOutShareFunds(t[0]->index));
	/* Not its own shares either. */
	CHECK(RunAs<Commands::ShareOfferCreate>(0, CompanyID(2), CompanyID(0), uint32_t{5000}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_TOO_CHEAP);
	const Money value = GetShareHoldingValue(t[0], 5000);
	CHECK(RunAs<Commands::ShareOfferCreate>(0, CompanyID(2), CompanyID(0), uint32_t{5000}, value).Succeeded());

	/* Nor shares of another company, through a low tender offer. */
	REQUIRE(RunAs<Commands::SharePublish>(2, uint32_t{5000}, Money{0}).Succeeded());
	REQUIRE(MarketTrade(0, 2, true, 1000).Succeeded());
	REQUIRE(RunAs<Commands::ShareTenderCreate>(1, CompanyID(2), Money{1}, false).Succeeded());
	const ShareOfferID id = _share_state.tenders.back().id;
	CHECK(RunAs<Commands::ShareTenderRespond>(0, id, ShareTenderAction::Accept, uint32_t{1000}).GetErrorMessage() == STR_ERROR_SHARES_TOO_CHEAP);
}

TEST_CASE("Shares - an offer cannot be accepted once the seller would have to pay more", "[shares]")
{
	ShareTestMoney t(3);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{9000}, Money{0}).Succeeded());
	t.Give(2, 0, 10000);
	t[1]->money = 10000000;
	REQUIRE(RunAs<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(2), uint32_t{10000}, Money{1000000}).Succeeded());
	const ShareOfferID id = _share_state.offers.back().id;
	CHECK(_share_state.offers.back().max_payment == 0);
	t[2]->money = 2000000;
	/* The shares are private, so their issuer has to agree first. */
	REQUIRE(RunAs<Commands::ShareOfferRespond>(2, id, ShareOfferAction::Approve, Money{INT64_MAX}).Succeeded());
	CHECK(RunAs<Commands::ShareOfferRespond>(1, id, ShareOfferAction::Accept, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_SHARES_PAYMENT_ROSE);
	t[2]->money = 500000;
	/* A lower worth makes the buyer pay, which it limits. */
	CHECK(RunAs<Commands::ShareOfferRespond>(1, id, ShareOfferAction::Accept, Money{999999}).GetErrorMessage() == STR_ERROR_SHARES_PRICE_LIMIT);
	CHECK(RunAs<Commands::ShareOfferRespond>(1, id, ShareOfferAction::Accept, Money{INT64_MAX}).Succeeded());
}

TEST_CASE("Shares - the seller of a tender offer is paid before the forced purchase is priced", "[shares]")
{
	ShareTestMoney t(3);
	t.Give(1, 2, 3000);
	t[1]->shares_public = true;
	t[0]->money = 2000000;
	REQUIRE(RunAs<Commands::ShareTenderCreate>(0, CompanyID(1), Money{104}, true).Succeeded());
	const ShareOfferID id = _share_state.tenders.back().id;
	REQUIRE(RunAs<Commands::ShareTenderRespond>(1, id, ShareTenderAction::Accept, uint32_t{7000}).Succeeded());
	/* With the price of its own shares the company is worth more than 104 a share, so the others keep theirs. */
	CHECK(t[1]->shares.Get(t[2]->index) == 3000);
	CHECK(t[1]->shares.Get(t[0]->index) == 7000);
	CHECK(t[1]->money == 1000000 + 7000 * 104);
}

TEST_CASE("Shares - a forced purchase pays for the dividend earned so far", "[shares]")
{
	ShareTestMarket t(2);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{3000}, Money{0}).Succeeded());
	const Money without = GetShareMinimumPrivatisationPrice(t[0], 3000);
	t[0]->cur_economy.income = 100000;
	t[0]->dividend_paid = 100 * SHARE_DIVIDEND_UNITS;
	const Money base = ShareMinimumPrivatisationPrice(GetSharePrivatisationValuation(t[0]), 10000, std::max<int64_t>(GetShareMomentum(t[0]), 0), 3000, t[0]->dividend_paid);
	CHECK(GetShareMinimumPrivatisationPrice(t[0], 3000) == base + 10);
	CHECK(base >= without - 10);
}

TEST_CASE("Shares - new shares cannot be issued in pieces which round up", "[shares]")
{
	ShareTestMoney t(1);
	t[0]->money = 10000;
	REQUIRE(t[0]->shares.Issue(SHARE_HOLDER_MARKET, 990000));
	t[0]->shares_public = true;
	CHECK(RunAs<Commands::ShareIssue>(0, uint32_t{1}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_ISSUE_TOO_SMALL);
	CHECK(RunAs<Commands::ShareIssue>(0, uint32_t{1000}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_ISSUE_TOO_SMALL);
}

TEST_CASE("Shares - own shares of the issuer do not count as other holders", "[shares]")
{
	ShareTestMoney t(2);
	CHECK_FALSE(HasOtherCompanyShareholders(t[0], t[1]->index));
	t.Give(0, 1, 100);
	CHECK_FALSE(HasOtherCompanyShareholders(t[0], t[1]->index));
	CHECK(HasOtherCompanyShareholders(t[0], t[0]->index));
}

TEST_CASE("Shares - loading drops identifiers used twice", "[shares]")
{
	ShareTestMoney t(2);
	const CompanyID a{0}, b{1};
	_share_state.next_id = 3;
	_share_state.offers.push_back({3, a, b, a, 1, 1, false});
	_share_state.offers.push_back({3, a, b, a, 2, 1, false});
	_share_state.tenders.push_back({3, a, b, 100, true, 1, 0});
	_share_state.tenders.push_back({0, a, b, 100, true, 1, 0});
	_share_state.tenders.push_back({4, a, b, 100, true, 1, 0});
	AfterLoadShares();
	REQUIRE(_share_state.offers.size() == 1);
	CHECK(_share_state.offers[0].shares == 1);
	REQUIRE(_share_state.tenders.size() == 1);
	CHECK(GetNextShareID() == 5);
}

TEST_CASE("Shares - no action takes money from the market while companies hold each other", "[shares]")
{
	double worst = 0;
	std::string worst_action;
	double worst_run = 0;
	uint done = 0;
	for (uint32_t seed = 1; seed <= 3000; seed++) {
		ShareTestMoney t(4);
		for (Company *c : t.companies) c->money = 10000000;

		uint64_t state = seed * UINT64_C(0x9E3779B97F4A7C15);
		auto rnd = [&state](uint32_t range) {
			state ^= state << 13;
			state ^= state >> 7;
			state ^= state << 17;
			return static_cast<uint32_t>((state >> 16) % range);
		};

		/* Start with circles of any strength, some shares on the market and some companies public. */
		const uint32_t counts[] = {1, 100, 1000, 2500, 4999, 5000, 9999, 10000};
		for (uint n = 0; n < 24; n++) {
			const uint target = rnd(4);
			const uint holder = rnd(5);
			const uint32_t shares = std::min(counts[rnd(8)], t[target]->shares.Get(t[target]->index));
			const CompanyID to = holder == 4 ? SHARE_HOLDER_MARKET : CompanyID(holder);
			if (shares == 0 || to == t[target]->index) continue;
			if (holder != 4 && !CanReceiveShares(to, t[target]->index, t[target]->index, shares)) continue;
			t.Give(target, holder == 4 ? UINT_MAX : holder, shares);
		}
		for (Company *c : t.companies) c->shares_public = rnd(2) == 0;
		REQUIRE(IsShareStructureOpen());

		const double start = t.MarketWealth();
		const Money total = t.TotalMoney() + _share_state.market_cash;
		std::string log;
		for (uint step = 0; step < 30; step++) {
			const uint actor = rnd(4);
			const uint other = (actor + 1 + rnd(3)) % 4;
			const uint target = rnd(4);
			uint32_t shares = counts[rnd(8)];
			const Company *c = t[target];
			const int64_t per_share = std::max<int64_t>(static_cast<int64_t>(GetShareHoldingValue(c, c->shares.Issued())) / c->shares.Issued(), 1);
			const int64_t factors[] = {0, 50, 100, 101, 150, 300};
			const int64_t price = per_share * factors[rnd(6)] / 100;
			if (std::ranges::any_of(t.companies, [](const Company *company) { return company->money < Money{100000} || company->money > Money{100000000000}; })) break;

			const double before = t.MarketWealth();
			const uint action = rnd(7);
			bool success = false;
			const std::string what = std::to_string(action) + ": " + std::to_string(actor) + ">" + std::to_string(target) + " x" + std::to_string(shares) + " @" + std::to_string(price) + " o" + std::to_string(other);
			switch (action) {
				case 0:
				case 1: {
					const uint32_t available = action == 0 ? c->shares.Get(SHARE_HOLDER_MARKET) : c->shares.Get(t[actor]->index);
					if (available == 0) break;
					success = MarketTrade(actor, target, action == 0, std::min(shares, available)).Succeeded();
					break;
				}
				case 2:
					success = RunAs<Commands::SharePublish>(actor, std::min(shares, t[actor]->shares.Get(t[actor]->index)), Money{0}).Succeeded();
					break;
				case 3:
					if (t[actor]->shares.Issued() > 1000000) break;
					if (const CompanyID parent = GetParentCompany(t[actor]->index); parent != CompanyID::Invalid()) {
						RunAs<Commands::ShareIssueApprove>(parent.base(), t[actor]->index, shares);
					}
					success = RunAs<Commands::ShareIssue>(actor, shares, Money{0}).Succeeded();
					break;
				case 4:
				case 5: {
					const uint32_t held = c->shares.Get(t[actor]->index);
					if (held == 0) break;
					shares = std::min(shares, held);
					success = Trade(actor, other, target, shares, Money{price * shares}).Succeeded();
					break;
				}
				default: {
					if (price == 0) break;
					const ShareOfferID id = GetNextShareID();
					success = RunAs<Commands::ShareTenderCreate>(actor, t[target]->index, Money{price}, rnd(2) == 0).Succeeded();
					if (success && std::ranges::find(_share_state.tenders, id, &ShareTender::id) != _share_state.tenders.end()) {
						for (uint holder = 0; holder < 4; holder++) {
							const uint32_t held = t[target]->shares.Get(t[holder]->index);
							if (holder == actor || held == 0 || rnd(2) != 0) continue;
							RunAs<Commands::ShareTenderRespond>(holder, id, ShareTenderAction::Accept, held);
						}
					}
					break;
				}
			}
			if (!success) continue;
			done++;
			log += what + "; ";
			t.CheckTotals();
			REQUIRE(t.TotalMoney() + _share_state.market_cash == total);
			REQUIRE(IsShareStructureOpen());
			const double loss = before - t.MarketWealth();
			if (loss > worst) {
				worst = loss;
				worst_action = "seed " + std::to_string(seed) + ": " + log;
			}
			worst_run = std::max(worst_run, start - t.MarketWealth());
		}
	}
	WARN(done << " actions with circles, the market lost at most " << worst << " by one of them. " << worst_action);
	WARN("over a whole sequence with circles the market lost at most " << worst_run);
	/* Rounding only: the claims are whole billionths of money up to 100000000000. */
	CHECK(worst < 1000);
	CHECK(worst_run < 1000);
}

TEST_CASE("Shares - timing of many companies which all hold each other", "[.shares-timing]")
{
	ShareTestMoney t(MAX_COMPANIES);
	for (uint target = 0; target < MAX_COMPANIES; target++) {
		for (uint holder = 0; holder < MAX_COMPANIES; holder++) {
			if (holder != target) t.Give(target, holder, 40);
		}
		t.Give(target, UINT_MAX, 100);
		t[target]->shares_public = true;
	}
	auto time = [](const char *name, auto action) {
		const auto begin = std::chrono::steady_clock::now();
		action();
		const auto took = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count();
		WARN(name << ": " << took / 1000.0 << " ms");
	};
	time("first valuation", [&]() { GetShareValuation(t[0]); });
	time("valuation again", [&]() { GetShareValuation(t[0]); });
	time("first market claim", [&]() { GetShareMarketClaim(t[0]->index); });
	time("market claim again", [&]() { GetShareMarketClaim(t[0]->index); });
	time("market buy", [&]() { CHECK(MarketTrade(1, 0, true, 100).Succeeded()); });
	time("market sell", [&]() { CHECK(MarketTrade(1, 0, false, 100).Succeeded()); });
	time("check of the structure", [&]() { CHECK(IsShareStructureOpen()); });
	time("month of all companies", [&]() { RecordShareMonths(); SharesMonthlyLoop(); });
	time("valuation of every company", [&]() { for (Company *c : Company::Iterate()) GetShareValuation(c); });
}

TEST_CASE("Shares - dividends owed by now cannot be sent or spent", "[shares]")
{
	ShareTestMarket t(3);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{5000}, Money{0}).Succeeded());
	t[0]->cur_economy.income = 200000;
	t[0]->dividend_paid = 100 * SHARE_DIVIDEND_UNITS;
	CHECK(GetShareUnpaidDividends(t[0]) == 100000);
	CHECK(GetShareFunds(t[0]->index) == t[0]->money - 100000);
	_current_company = t[0]->index;
	const Money all = GetShareFunds(t[0]->index);
	const std::optional<Money> market = GetShareTransferPayment(t[0]->index, t[1]->index, all);
	REQUIRE(market.has_value());
	CHECK(Command<Commands::GiveMoney>::Do(DoCommandFlags{}, all, t[1]->index).Failed());
}

TEST_CASE("Shares - an agreement to send money counts once", "[shares]")
{
	ShareTestCompanies t(3);
	t[0]->shares.Move(t[0]->index, t[1]->index, 3000);
	t[0]->shares.Move(t[0]->index, t[2]->index, 3000);
	_share_state.money_requests.push_back({1, t[0]->index, t[1]->index, 1, {t[1]->index, t[1]->index, t[0]->index}});
	CHECK(GetShareMoneyVotes(_share_state.money_requests[0]) == 7000);
	_share_state.money_requests.push_back({2, t[1]->index, t[0]->index, 1, {t[2]->index}});
	AfterLoadShares();
	REQUIRE(_share_state.money_requests.size() == 2);
	CHECK(_share_state.money_requests[0].approved == std::vector<CompanyID>{t[1]->index});
	CHECK(_share_state.money_requests[1].approved.empty());
}

/**
 * A company raises its dividend through the months, its shares are sold at the higher rate, and it lowers it again.
 * With \a friend_buys a second company of the same player buys the shares from the market before the raise, sells
 * them after it and buys them back later, otherwise the company sells its own ones and buys them back. The same months
 * pass with the same mood of the market whatever is done.
 * @return Money of both companies at the end, less what they earned.
 */
static int64_t RaiseSellLower(bool trade, bool raise, bool friend_buys, uint32_t published, uint32_t sold, uint wait, uint32_t seed, uint *months_up)
{
	ShareTestMarket t(2);
	_share_state.market_cash = 1000000000;
	t[0]->money = 20000000;
	t[1]->money = 1000000000; // Buying all shares at once costs half as much again as they are worth.
	REQUIRE(RunAs<Commands::SharePublish>(0, published, Money{0}).Succeeded());
	t[0]->share_history.assign(SHARE_HISTORY_MONTHS, {60000, 0, 0});

	uint month = 0;
	int64_t earned = 0;
	auto pass = [&]() {
		/* The dividend takes random numbers only while it rises, which must not change what follows. */
		_random.SetSeed(seed * 1000 + month);
		Earn(t[0], 60000);
		earned += 60000;
		PassMonth(month++);
	};

	const uint seller = friend_buys ? 1 : 0;
	if (friend_buys) REQUIRE(MarketTrade(seller, 0, true, sold).Succeeded());
	if (raise) REQUIRE(RunAs<Commands::ShareSetDividend>(0, uint8_t{100}).Succeeded());
	uint up = 0;
	for (uint i = 0; i < 100; i++) {
		if (t[0]->dividend_paid < 100 * SHARE_DIVIDEND_UNITS) up++;
		pass();
	}
	if (raise) CHECK(t[0]->dividend_paid == 100 * SHARE_DIVIDEND_UNITS);
	if (months_up != nullptr) *months_up = up;

	if (trade) REQUIRE(MarketTrade(seller, 0, false, sold).Succeeded());
	REQUIRE(RunAs<Commands::ShareSetDividend>(0, uint8_t{35}).Succeeded());
	for (uint i = 0; i < wait; i++) pass();
	if (trade) REQUIRE(MarketTrade(seller, 0, true, sold).Succeeded());
	/* The dividends of the running quarter are paid with its end. */
	while (month % 3 != 0) pass();
	return static_cast<int64_t>(t[0]->money + t[1]->money) - earned;
}

TEST_CASE("Shares - raising the dividend month by month, selling and lowering it does not gain", "[shares]")
{
	uint rounds = 0;
	uint total_up = 0;
	/* Best result against doing nothing, and against the same trades without the raise. */
	int64_t best[2] = {INT64_MIN, INT64_MIN};
	int64_t best_raise[2] = {INT64_MIN, INT64_MIN};
	for (bool friend_buys : {false, true}) {
		for (uint32_t sold : {100U, 1000U, 3000U, 10000U}) {
			/* A company can only sell all of its own shares when it has not gone public with some of them before. */
			if (!friend_buys && sold == 10000) continue;
			const uint32_t published = friend_buys ? sold : 1000;
			for (uint wait : {0U, 3U, 12U, 36U, 120U, 600U}) {
				const uint32_t seed = 1000 + wait + sold;
				uint up = 0;
				const int64_t with = RaiseSellLower(true, true, friend_buys, published, sold, wait, seed, &up);
				const int64_t nothing = RaiseSellLower(false, false, friend_buys, published, sold, wait, seed, nullptr);
				const int64_t without = RaiseSellLower(true, false, friend_buys, published, sold, wait, seed, nullptr);
				if (friend_buys && sold == 10000 && wait == 600) WARN("second company, all shares: the raise adds " << with - without << " to a round which loses " << nothing - with << " as a whole");
				CHECK(with < nothing);
				best[friend_buys] = std::max(best[friend_buys], (with - nothing) * 10000 / sold);
				best_raise[friend_buys] = std::max(best_raise[friend_buys], with - without);
				total_up += up;
				rounds++;
			}
		}
	}
	/* 65 points at 2 a month on average. */
	CHECK(total_up > rounds * 25);
	CHECK(total_up < rounds * 45);
	WARN("raising from 35% to 100% took " << total_up / rounds << " months on average");
	WARN("best round against doing nothing, per 10000 shares: own shares " << best[0] << ", a second company " << best[1]);
	WARN("most the raise adds to a sale and purchase which is made anyway: own shares " << best_raise[0] << ", a second company " << best_raise[1]);
}

/** Mood of the market and of one company, for the tests of the dividend rate. */
struct ShareTestMood {
	int32_t wave;
	int32_t mood;
	int32_t bubble;
	int fluct; ///< Zero or less in a recession.
};

static constexpr ShareTestMood SHARE_TEST_MOODS[] = {
	{0, 0, 0, 100}, {-600, -900, 0, -100}, {2000, 3000, 2000, 100}, {-600, 3000, 2000, 100}, {2000, -900, 0, 100}, {0, 20, 0, 100}, {0, -20, 0, -100},
};

TEST_CASE("Shares - the dividend rate changes a price by less than the difference of buying and selling", "[shares]")
{
	for (const ShareTestMood &m : SHARE_TEST_MOODS) {
		const int64_t without = int64_t{GetShareMoodFactor(m.wave, m.mood, m.bubble, m.fluct <= 0)} * 1000;
		for (uint32_t rate = 0; rate <= 100; rate++) {
			const int64_t factor = GetShareRatedMoodFactor(m.wave, m.mood, m.bubble, m.fluct <= 0, rate * SHARE_DIVIDEND_UNITS);
			CHECK(factor >= without * 970 / 1000);
			CHECK(factor <= without * 1030 / 1000);
			if (rate == SHARE_LISTING_DIVIDEND) CHECK(factor == without);
		}
	}
	/* Without any speculation only the price factor acts: 0.98, 1 and 1.02. */
	CHECK(GetShareRatedMoodFactor(0, 0, 0, false, 0) == 980000);
	CHECK(GetShareRatedMoodFactor(0, 0, 0, false, 35 * SHARE_DIVIDEND_UNITS) == 1000000);
	CHECK(GetShareRatedMoodFactor(0, 0, 0, false, 100 * SHARE_DIVIDEND_UNITS) == 1020000);
	/* A speculation of 1% swings by 1.2% without dividend and by 0.8% with all of the profit paid. */
	CHECK(GetShareRatedMoodFactor(0, 10, 0, false, 0) == 1012 * 980);
	CHECK(GetShareRatedMoodFactor(0, 10, 0, false, 100 * SHARE_DIVIDEND_UNITS) == 1008 * 1020);
}

/** Money of the two companies of one player, after a trade and its reverse with the dividend rate changed in between. */
enum class ShareRoundTrip : uint8_t {
	OwnSellBuyBack,    ///< A company sells its own shares and buys them back.
	FriendSellBuyBack, ///< A second company sells shares of the first and buys them back.
	FriendBuySell,     ///< A second company buys shares of the first and sells them again.
	IssueBuyBack,      ///< A company issues new shares and buys as many back.
	IssueFriendBuys,   ///< A company issues new shares and a second company buys as many.
	HoldingSellBuyBack, ///< A company sells its own shares while it holds those of another, whose rate changes.
};

static int64_t ShareRoundTripResult(ShareRoundTrip trip, const ShareTestMood &m, uint32_t first, uint32_t second, uint32_t shares, int64_t profit)
{
	ShareTestMarket t(3);
	_settings_game.economy.share_speculation = true;
	AutoRestoreBackup fluct{_economy.fluct, static_cast<decltype(_economy.fluct)>(m.fluct)};
	_share_state.market_cash = 1000000000000;
	for (Company *c : t.companies) {
		c->shares_public = true;
		c->share_history.assign(SHARE_HISTORY_MONTHS, {profit / 12, 0, 0});
		c->share_mood = m.mood;
		c->share_bubble = m.bubble;
	}
	_share_state.wave = m.wave;
	/* Money in a price only adds to what is lost between buying and selling, so the company whose shares are traded
	 * has none where a second company trades, and else as little as it needs to buy them back. */
	const bool friend_trades = trip == ShareRoundTrip::FriendSellBuyBack || trip == ShareRoundTrip::FriendBuySell || trip == ShareRoundTrip::IssueFriendBuys;
	t[0]->money = friend_trades ? 0 : 1000000 + 30 * profit;
	t[1]->money = 1000000000000;
	t[2]->money = 0;
	/* Companies buying their own shares pay more the more of them others hold, so there are none for these. */
	if (friend_trades) REQUIRE(t[0]->shares.Move(t[0]->index, SHARE_HOLDER_MARKET, 3000));
	if (trip == ShareRoundTrip::FriendSellBuyBack) REQUIRE(t[0]->shares.Move(t[0]->index, t[1]->index, shares));
	if (trip == ShareRoundTrip::HoldingSellBuyBack) {
		/* A part of what the first company is worth are shares of the third. */
		REQUIRE(t[2]->shares.Move(t[2]->index, t[0]->index, 4000));
	}
	/* The rate which counts is that of the company whose shares these are, or of the one held. */
	Company *paying = trip == ShareRoundTrip::HoldingSellBuyBack ? t[2] : t[0];

	const Money before = t[0]->money + t[1]->money;
	paying->dividend_paid = first * SHARE_DIVIDEND_UNITS;
	switch (trip) {
		case ShareRoundTrip::OwnSellBuyBack:
		case ShareRoundTrip::HoldingSellBuyBack:
			REQUIRE(MarketTrade(0, 0, false, shares).Succeeded());
			paying->dividend_paid = second * SHARE_DIVIDEND_UNITS;
			REQUIRE(MarketTrade(0, 0, true, shares).Succeeded());
			break;

		case ShareRoundTrip::FriendSellBuyBack:
			REQUIRE(MarketTrade(1, 0, false, shares).Succeeded());
			paying->dividend_paid = second * SHARE_DIVIDEND_UNITS;
			REQUIRE(MarketTrade(1, 0, true, shares).Succeeded());
			break;

		case ShareRoundTrip::FriendBuySell:
			REQUIRE(MarketTrade(1, 0, true, shares).Succeeded());
			paying->dividend_paid = second * SHARE_DIVIDEND_UNITS;
			REQUIRE(MarketTrade(1, 0, false, shares).Succeeded());
			break;

		case ShareRoundTrip::IssueBuyBack:
		case ShareRoundTrip::IssueFriendBuys: {
			REQUIRE(RunAs<Commands::ShareIssue>(0, shares, Money{0}).Succeeded());
			paying->dividend_paid = second * SHARE_DIVIDEND_UNITS;
			const uint buyer = trip == ShareRoundTrip::IssueBuyBack ? 0 : 1;
			REQUIRE(MarketTrade(buyer, 0, true, shares).Succeeded());
			break;
		}
	}
	return static_cast<int64_t>(t[0]->money + t[1]->money - before);
}

TEST_CASE("Shares - changing the dividend rate between a trade and its reverse never gains", "[shares]")
{
	int64_t best = INT64_MIN;
	uint trips = 0;
	for (ShareRoundTrip trip : {ShareRoundTrip::OwnSellBuyBack, ShareRoundTrip::FriendSellBuyBack, ShareRoundTrip::FriendBuySell,
			ShareRoundTrip::IssueBuyBack, ShareRoundTrip::IssueFriendBuys, ShareRoundTrip::HoldingSellBuyBack}) {
		for (const ShareTestMood &m : SHARE_TEST_MOODS) {
			for (auto [high, low] : {std::pair<uint32_t, uint32_t>{100, 0}, {100, 35}, {35, 0}, {70, 10}}) {
				for (uint32_t shares : {100U, 1000U, 3000U}) {
					for (int64_t profit : {0, 720000, 100000000}) {
						for (bool upwards : {false, true}) {
							/* Selling at the high rate and buying back at the low one, or the other way round. */
							const bool buys_first = trip == ShareRoundTrip::FriendBuySell;
							const uint32_t first = buys_first != upwards ? low : high;
							const uint32_t second = buys_first != upwards ? high : low;
							CAPTURE(static_cast<int>(trip), m.wave, m.mood, m.bubble, m.fluct, first, second, shares, profit);
							const int64_t result = ShareRoundTripResult(trip, m, first, second, shares, profit);
							if (trip == ShareRoundTrip::IssueFriendBuys && profit == 0) {
								/* A company with nothing counts as SHARE_MIN_VALUATION, which new shares are paid for. That
								 * gives a little with or without a change of the rate. */
								CHECK(result <= std::max<int64_t>(ShareRoundTripResult(trip, m, second, second, shares, profit), 0));
								CHECK(result < SHARE_MIN_VALUATION / 10);
							} else {
								CHECK(result <= 0);
								best = std::max(best, result);
							}
							trips++;
						}
					}
				}
			}
		}
	}
	WARN(trips << " round trips with the rate changed at once, the best one gets " << best);
}

TEST_CASE("Shares - buyers pay on top and the market takes only so much a month", "[shares]")
{
	CHECK(AddShareBuyPremium(1000000, 0) == 1000000);
	CHECK(AddShareBuyPremium(1000000, 35 * SHARE_DIVIDEND_UNITS) == 1035000);
	CHECK(AddShareBuyPremium(1000000, 100 * SHARE_DIVIDEND_UNITS) == 1100000);
	CHECK(GetShareIntakeLimit(10000, 0) == 500);
	CHECK(GetShareIntakeLimit(10000, 35 * SHARE_DIVIDEND_UNITS) == 850);
	CHECK(GetShareIntakeLimit(10000, 100 * SHARE_DIVIDEND_UNITS) == 1500);
	CHECK(GetShareIntakeLimit(SHARES_MAX_ISSUED, 100 * SHARE_DIVIDEND_UNITS) == SHARES_MAX_ISSUED / 100 * 15);

	ShareTestMarket t(2);
	for (Company *c : t.companies) c->share_intake = 0;
	_share_state.market_cash = 1000000000;
	t[1]->money = 100000000;
	/* Going public sets the rate which the limit follows from. */
	CHECK(RunAs<Commands::SharePublish>(0, uint32_t{851}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_INTAKE_LIMIT);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{500}, Money{0}).Succeeded());
	CHECK(GetShareIntakeRoom(t[0]) == 350);
	/* Sales by others, by the company and new shares count together. */
	REQUIRE(MarketTrade(1, 0, true, 400).Succeeded());
	CHECK(GetShareIntakeRoom(t[0]) == 350);
	CHECK(MarketTrade(1, 0, false, 351).GetErrorMessage() == STR_ERROR_SHARES_INTAKE_LIMIT);
	REQUIRE(MarketTrade(1, 0, false, 100).Succeeded());
	CHECK(MarketTrade(0, 0, false, 251).GetErrorMessage() == STR_ERROR_SHARES_INTAKE_LIMIT);
	REQUIRE(MarketTrade(0, 0, false, 100).Succeeded());
	CHECK(RunAs<Commands::ShareIssue>(0, uint32_t{151}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_INTAKE_LIMIT);
	REQUIRE(RunAs<Commands::ShareIssue>(0, uint32_t{150}, Money{0}).Succeeded());
	/* New shares of this month do not raise its limit. */
	CHECK(GetShareIntakeRoom(t[0]) == 0);
	CHECK(RunAs<Commands::ShareIssue>(0, uint32_t{1}, Money{0}).GetErrorMessage() == STR_ERROR_SHARES_INTAKE_LIMIT);
	SharesMonthlyLoop();
	CHECK(GetShareIntakeRoom(t[0]) == GetShareIntakeLimit(10150, t[0]->dividend_paid));

	/* The market asks more of buyers the higher the rate is, and pays sellers nothing on top. */
	t[0]->dividend_paid = 0;
	const Money buy_low = GetShareBuyCost(t[0], 100);
	const Money sell_low = GetShareSaleProceeds(t[0], t[1]->index, 100);
	t[0]->dividend_paid = 100 * SHARE_DIVIDEND_UNITS;
	CHECK(GetShareBuyCost(t[0], 100) > Money{MulDivShares(static_cast<int64_t>(buy_low), 1095, 1000, false)});
	CHECK(GetShareSaleProceeds(t[0], t[1]->index, 100) < Money{MulDivShares(static_cast<int64_t>(sell_low), 1031, 1000, false)});
}

/** How much a company gains which sells shares to the market, lets new ones be issued and buys as many back, or the other
 * way round. */
static int64_t TradeAroundIssues(uint months, bool parent_buys, uint32_t new_shares, bool buy_first, Money loan)
{
	ShareTestMarket t(2);
	t[0]->money = 0;
	t[0]->current_loan = loan;
	t[1]->money = 40000000;
	_share_state.market_cash = 400000000;
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1000}, Money{0}).Succeeded());
	if (parent_buys) {
		REQUIRE(Trade(0, 1, 0, 9000, 0).Succeeded());
	} else {
		REQUIRE(RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), true, uint32_t{500}, Money{INT64_MAX}).Succeeded());
	}
	t[0]->share_momentum = 0;
	t[0]->share_intake = 0;
	t[0]->share_intake_issued = 0;

	const Money before = t[1]->money + (parent_buys ? t[0]->money : Money{0});
	REQUIRE(RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), buy_first, uint32_t{500}, Money{buy_first ? INT64_MAX : 0}).Succeeded());
	for (uint month = 0; month < months; month++) {
		t[0]->share_intake = 0;
		t[0]->share_intake_issued = 0;
		if (parent_buys) {
			REQUIRE(RunAs<Commands::ShareAllot>(1, CompanyID(0), new_shares, Money{INT64_MAX}).Succeeded());
		} else {
			REQUIRE(RunAs<Commands::ShareIssue>(0, GetShareIntakeRoom(t[0]), Money{0}).Succeeded());
		}
	}
	t[0]->share_intake = 0;
	REQUIRE(RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), !buy_first, uint32_t{500}, Money{buy_first ? 0 : INT64_MAX}).Succeeded());
	return static_cast<int64_t>(t[1]->money + (parent_buys ? t[0]->money : Money{0}) - before);
}

TEST_CASE("Shares - trading around new shares does not pay", "[shares]")
{
	for (bool buy_first : {false, true}) {
		CAPTURE(buy_first);
		for (uint months : {1U, 6U, 12U, 24U, 36U}) {
			CAPTURE(months);
			CHECK(TradeAroundIssues(months, false, 0, buy_first, 0) < 0);
			CHECK(TradeAroundIssues(months, false, 0, buy_first, 600000) < 0);
		}
		for (uint32_t new_shares : {10000U, 30000U, 90000U}) {
			CAPTURE(new_shares);
			CHECK(TradeAroundIssues(1, true, new_shares, buy_first, 0) < 0);
			CHECK(TradeAroundIssues(1, true, new_shares, buy_first, 600000) < 0);
		}
	}
}

TEST_CASE("Shares - what was traded lately counts against those who go on, for a while", "[shares]")
{
	ShareTestMarket t(2);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{2000}, Money{0}).Succeeded());
	t[1]->money = 5000000;
	t[0]->share_momentum = 0;
	const Money calm = GetShareBuyCost(t[0], 100);

	REQUIRE(RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), true, uint32_t{1000}, Money{INT64_MAX}).Succeeded());
	CHECK(GetShareMomentum(t[0]) == 1000);
	CHECK(GetShareBuyCost(t[0], 100) > calm);
	REQUIRE(RunAs<Commands::ShareMarketTrade>(1, CompanyID(0), false, uint32_t{600}, Money{0}).Succeeded());
	CHECK(GetShareMomentum(t[0]) == 400);

	/* Half of it is gone every month. */
	_current_company = OWNER_NONE;
	SharesMonthlyLoop();
	CHECK(GetShareMomentum(t[0]) == 200);

	/* Never more than half of the shares either way. */
	t[0]->share_momentum = -1000000;
	CHECK(GetShareMomentum(t[0]) == -5000);
}

TEST_CASE("Shares - new shares add what they bring to the value, also with debts", "[shares]")
{
	ShareTestMarket t(2);
	REQUIRE(RunAs<Commands::SharePublish>(0, uint32_t{1000}, Money{0}).Succeeded());
	/* Its earnings make it worth something although it owes more than it has. */
	t[0]->money = 0;
	t[0]->current_loan = 500000;
	Money before = GetShareValuation(t[0]);
	CHECK(before == 500000);
	const CommandCost issued = RunAs<Commands::ShareIssue>(0, uint32_t{400}, Money{0});
	REQUIRE(issued.Succeeded());
	CHECK(GetShareValuation(t[0]) == before - issued.GetCost());

	/* The same when its parent takes them. */
	REQUIRE(Trade(0, 1, 0, 9000, 0).Succeeded());
	before = GetShareValuation(t[0]);
	const CommandCost allotted = RunAs<Commands::ShareAllot>(1, CompanyID(0), uint32_t{1000}, Money{INT64_MAX});
	REQUIRE(allotted.Succeeded());
	CHECK(GetShareValuation(t[0]) == before + allotted.GetCost());
}
