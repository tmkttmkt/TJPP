/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/**
 * @file share_market.cpp Prices, funds, dividends and tender offers of the stock market.
 *
 * The value of a company has two sides. Its earnings count with several years of the profit which can be expected, and
 * more for the part which is paid out as dividend; both are multiplied by the mood of the whole market and by the
 * speculation in the company, which are random walks without a direction to read. Its money, vehicles, debts and the
 * shares it holds count as they are at this very moment, so that turning one of them into another changes nothing.
 *
 * Everybody trades at the same price. It depends on the value of the company and, for the earnings without the dividend,
 * on the part of its shares the market holds: with x of N shares on the market one share of it is worth
 * earnings / N * (1.25 - 0.5 x / N). A trade costs the integral of this line, so splitting an order does not change the
 * total. Everything else is the same for every share. The market charges above and pays below this value.
 *
 * Money which leaves a company takes away a part of what the shares of the market are worth. Whenever that happens the
 * company pays the market for its part, see #GetShareMarketPayment.
 */

#include "stdafx.h"
#include "asset_transfer.h"
#include "command_type.h"
#include "company_base.h"
#include "company_func.h"
#include "economy_func.h"
#include "share_base.h"
#include "share_func.h"
#include "share_gui.h"
#include "share_solve.h"
#include "town.h"
#include "vehicle_base.h"
#include "aircraft.h"
#include "window_func.h"
#include "core/random_func.hpp"

#include <chrono>

#include "safeguards.h"

/** Buy and sell prices are this many thousandths above and below the value of the shares. */
static constexpr int64_t SHARE_PRICE_SPREAD = 30;
/** Money the market receives each month per inhabitant of all towns, before inflation. */
static constexpr uint64_t SHARE_MARKET_INFLOW_PER_PERSON = 2;
/**
 * Years of expected profit a company is worth besides what it has got. The dividend rate is not part of a price: a
 * company pays dividends with money of which the holders of its shares own a part themselves, so who paid for a higher
 * rate could be sold shares, have the rate lowered and sell them back cheaper by what had been paid out.
 */
static constexpr int64_t SHARE_PROFIT_YEARS = 4;

/*
 * How the market takes to the dividend rate. Each pair is the value at a rate of 0% and at 100%, in thousandths of the
 * value at SHARE_LISTING_DIVIDEND, with straight lines between.
 */
static constexpr int64_t SHARE_RATE_PRICE_AT_NONE = 980;        ///< Factor on the earnings part of a price.
static constexpr int64_t SHARE_RATE_PRICE_AT_ALL = 1020;
static constexpr int64_t SHARE_RATE_SPECULATION_AT_NONE = 1200; ///< Factor on the swings of the speculation in a company.
static constexpr int64_t SHARE_RATE_SPECULATION_AT_ALL = 800;
/**
 * Most a price changes with the dividend rate through both together, in thousandths. It stays within the difference
 * between buying and selling, so that raising the rate, selling, lowering it and buying back never gains.
 */
static constexpr int64_t SHARE_RATE_PRICE_LIMIT = 30;

/** Largest monthly change of the mood of the whole market, in thousandths of its level. */
static constexpr int32_t SHARE_WAVE_STEP = 15;
/** Range of the mood of the whole market, in thousandths around normal prices. */
static constexpr int32_t SHARE_WAVE_LOW = -600;
static constexpr int32_t SHARE_WAVE_HIGH = 2000;
/** Largest monthly change of the speculation in one company, in thousandths of its level. */
static constexpr int32_t SHARE_MOOD_STEP = 30;
/**
 * Range of the speculation in one company. It is very wide and there is no return to normal prices: every limit and
 * every return would make prices predictable.
 */
static constexpr int32_t SHARE_MOOD_LOW = -850;
static constexpr int32_t SHARE_MOOD_HIGH = 4000;
/** Sudden jump of the speculation, up or down, in thousandths of its level. */
static constexpr int32_t SHARE_JUMP = 200;
/** Start of a bubble, in thousandths. It is taken from the speculation, so the price does not change at once. */
static constexpr int32_t SHARE_BUBBLE_START = 100;
static constexpr int32_t SHARE_BUBBLE_MAX = 2000;
/**
 * Price during a recession, in thousandths. A recession ends, so this is a sure rise; it must therefore be smaller than
 * the difference between buying and selling price.
 */
static constexpr uint32_t SHARE_RECESSION_FACTOR = 950;

/**
 * Calculate value * factor / divisor, with a product of 128 bits. None of the values may be negative.
 * @param value The value.
 * @param factor Factor.
 * @param divisor Divisor, not zero.
 * @param round_up Round up instead of down.
 * @return The result, INT64_MAX when it does not fit.
 */
int64_t MulDivShares(int64_t value, int64_t factor, int64_t divisor, bool round_up)
{
	assert(value >= 0 && factor >= 0 && divisor > 0);
	const uint64_t a = value;
	const uint64_t b = factor;
	const uint64_t d = divisor;

	const uint64_t a_low = a & 0xFFFFFFFF, a_high = a >> 32;
	const uint64_t b_low = b & 0xFFFFFFFF, b_high = b >> 32;
	const uint64_t low_low = a_low * b_low, low_high = a_low * b_high, high_low = a_high * b_low;
	const uint64_t middle = (low_low >> 32) + (low_high & 0xFFFFFFFF) + (high_low & 0xFFFFFFFF);
	const uint64_t low = (middle << 32) | (low_low & 0xFFFFFFFF);
	const uint64_t high = a_high * b_high + (low_high >> 32) + (high_low >> 32) + (middle >> 32);
	if (high >= d) return INT64_MAX;

	/* Long division bit by bit. The remainder stays below the divisor, which is below 2^63. */
	uint64_t remainder = high;
	uint64_t quotient = 0;
	for (int bit = 63; bit >= 0; bit--) {
		remainder = (remainder << 1) | ((low >> bit) & 1);
		quotient <<= 1;
		if (remainder >= d) {
			remainder -= d;
			quotient |= 1;
		}
	}
	/* Checked before rounding up, which would otherwise turn the largest number into zero. */
	if (quotient >= uint64_t{INT64_MAX}) return INT64_MAX;
	if (round_up && remainder != 0) quotient++;
	return static_cast<int64_t>(quotient);
}

/** Limit a valuation to its allowed range. */
static Money ClampValuation(int64_t value)
{
	return Clamp<int64_t>(value, SHARE_MIN_VALUATION, SHARE_MAX_VALUATION);
}

/** Limit an amount to the range in which the sums and products of a valuation cannot overflow. */
static int64_t ClampAmount(Money amount)
{
	return Clamp<int64_t>(static_cast<int64_t>(amount), -SHARE_MAX_VALUATION, SHARE_MAX_VALUATION);
}

/** The part of a valuation which follows from the profit of a year, without the mood of the market. */
static int64_t ShareEarningsValue(Money profit)
{
	return std::max<int64_t>(ClampAmount(profit), 0) * SHARE_PROFIT_YEARS;
}

/**
 * What property which earns money is worth: as the figures of a company enter its valuation, without any limits.
 * @param yearly_profit Profit the property makes in a year.
 * @param balance Money it turns into at once.
 * @return The value.
 */
Money GetShareAssetValue(Money yearly_profit, Money balance)
{
	return Money{ShareEarningsValue(std::max<Money>(yearly_profit, 0))} + std::max<Money>(balance, 0);
}

/**
 * Valuation following from the figures of a company, without the mood of the market.
 * @param profit Expected profit of a year.
 * @param balance Money, vehicles and shares less debts, counted as they are.
 * @return The valuation, between #SHARE_MIN_VALUATION and #SHARE_MAX_VALUATION.
 */
Money CalculateShareValuation(Money profit, Money balance)
{
	return ClampValuation(ShareEarningsValue(profit) + ClampAmount(balance));
}

/**
 * Profit a company can be expected to make in a year: the profit of the last twelve months, raised or lowered by the
 * growth of its income against the twelve months before. The current month counts with what has happened so far, and
 * the month a year ago with the part which is not yet replaced, so the figure has no step at the end of a month.
 * @param c The company.
 * @return The expected profit, not negative.
 */
Money GetShareExpectedProfit(const Company *c)
{
	const std::vector<ShareMonth> &history = c->share_history;
	const int64_t elapsed = Clamp((EconTime::CurDay() - 1) * 1000 / 30, 0, 1000);

	int64_t income = ClampAmount(c->cur_economy.income - c->share_seen_income);
	int64_t profit = income + ClampAmount(c->cur_economy.expenses - c->share_seen_expenses);
	int64_t previous_income = 0;
	for (size_t i = 0; i < history.size() && i < SHARE_HISTORY_MONTHS; i++) {
		const int64_t month_income = ClampAmount(history[i].income);
		/* Part of the month which belongs to the newer year, in thousandths. */
		const int64_t newer = i < 11 ? 1000 : (i == 11 ? 1000 - elapsed : 0);
		const int64_t older = i < 11 ? 0 : (i == 11 ? elapsed : (i < 23 ? 1000 : 1000 - elapsed));
		income += month_income * newer / 1000;
		profit += (month_income + ClampAmount(history[i].expenses)) * newer / 1000;
		previous_income += month_income * older / 1000;
	}

	const int64_t expected = std::max<int64_t>(ClampAmount(profit), 0);
	/* Growth is only known after two years, and limited to doubling. */
	if (history.size() < SHARE_HISTORY_MONTHS || previous_income <= 0) return expected;
	const int64_t growth = Clamp<int64_t>(MulDivShares(std::max<int64_t>(ClampAmount(income), 0), 1000, previous_income, false), 0, 2000);
	return MulDivShares(expected, growth, 1000, false);
}

/** Money for the dividends of the running quarter, as far as it has passed, if all shares got them. */
static int64_t GetShareDividendPool(const Company *c, uint32_t paid)
{
	const int64_t profit = ClampAmount(c->cur_economy.income + c->cur_economy.expenses);
	if (profit <= 0) return 0;
	return MulDivShares(profit, paid, 100 * SHARE_DIVIDEND_UNITS, false);
}

/** Part of a dividend pool which the company pays to the other holders, rounded down for each one as when it is paid. */
static int64_t GetShareDividendOwed(const Company *c, int64_t pool)
{
	const uint32_t issued = c->shares.Issued();
	int64_t owed = 0;
	for (const ShareHolding &h : c->shares.Holdings()) {
		if (h.holder != c->index) owed += MulDivShares(pool, h.shares, issued, false);
	}
	return owed;
}

/** What the property of each company is worth, by the number of the company. */
using SharePropertyValues = std::array<Money, MAX_COMPANIES>;

static uint _share_property_scopes; ///< Number of #SharePropertyScope in being.
static std::optional<SharePropertyValues> _share_property; ///< Property added up while there is one.

SharePropertyScope::SharePropertyScope()
{
	_share_property_scopes++;
}

SharePropertyScope::~SharePropertyScope()
{
	if (--_share_property_scopes == 0) _share_property.reset();
}

/** Add up the property of all companies at once, as a valuation needs that of every company it holds shares of. */
static SharePropertyValues GetSharePropertyValues()
{
	if (_share_property.has_value()) return *_share_property;

	SharePropertyValues values{};
	for (const Vehicle *v : Vehicle::Iterate()) {
		if (v->owner.base() >= MAX_COMPANIES || HasBit(v->subtype, GVSF_VIRTUAL)) continue;
		if (v->type == VehicleType::Train || v->type == VehicleType::Road || v->type == VehicleType::Ship ||
				(v->type == VehicleType::Aircraft && Aircraft::From(v)->IsNormalAircraft())) {
			values[v->owner.base()] += v->value;
		}
	}
	AddAssetPropertyValues(values);
	if (_share_property_scopes != 0) _share_property = values;
	return values;
}

/** Property as last added up for drawing windows. */
static std::optional<SharePropertyValues> _share_display_property;
static std::chrono::steady_clock::time_point _share_display_time; ///< When #_share_display_property was added up.

SharePropertyDisplayScope::SharePropertyDisplayScope()
{
	/* Do not change what an outer scope works with. */
	if (_share_property_scopes != 1) return;

	const auto now = std::chrono::steady_clock::now();
	if (!_share_display_property.has_value() || now - _share_display_time >= std::chrono::seconds(10)) {
		_share_display_property = GetSharePropertyValues();
		_share_display_time = now;
	}
	_share_property = _share_display_property;
}

/** Add up the property again the next time it is drawn. */
void ResetSharePropertyDisplay()
{
	_share_display_property.reset();
}

/**
 * Dividends a company has to pay at the end of the running quarter for the profit made so far. This money is spent
 * already: a company sending it away or buying shares with it could go bankrupt and leave the dividend as new money.
 * @param c The company.
 * @return The money, not negative.
 */
Money GetShareUnpaidDividends(const Company *c)
{
	if (!_settings_game.economy.allow_shares) return 0;
	return GetShareDividendOwed(c, GetShareDividendPool(c, c->dividend_paid));
}

/** #GetShareBalance with the property added up before. */
static Money GetShareBalance(const Company *c, uint32_t paid, const SharePropertyValues &property)
{
	const Money owed = GetShareDividendOwed(c, GetShareDividendPool(c, paid));
	return c->money - c->current_loan - owed + property[c->index.base()];
}

/**
 * Money and property of a company less its loan and the dividends it owes by now, without the shares it holds. Vehicles
 * count with what they sell for. Track, roads, stations and the like count with what building them would cost, see
 * #GetAssetTileValue: they can be moved to another company, and would else leave without the market getting its part.
 * @param c The company.
 * @param paid Paid dividend rate which the owed dividends follow from.
 * @return The value, negative when the debts are larger. Shares the company holds may make up for that.
 */
Money GetShareBalance(const Company *c, uint32_t paid)
{
	return GetShareBalance(c, paid, GetSharePropertyValues());
}

/** Earnings part of the valuation following from the current figures, without the mood of the market. */
Money GetShareBaseValuation(const Company *c)
{
	return ShareEarningsValue(GetShareExpectedProfit(c));
}

/**
 * How much the mood of the market changes a price.
 * @param wave Mood of the whole market.
 * @param mood Speculation in the company.
 * @param bubble Bubble of the company.
 * @param recession Whether the economy is in a recession.
 * @return Factor in thousandths.
 */
uint32_t GetShareMoodFactor(int32_t wave, int32_t mood, int32_t bubble, bool recession)
{
	const int64_t market = Clamp(1000 + wave, 100, 10000);
	const int64_t company = Clamp<int64_t>(int64_t{1000} + mood + bubble, 100, 10000);
	int64_t factor = market * company / 1000;
	if (recession) factor = factor * SHARE_RECESSION_FACTOR / 1000;
	return static_cast<uint32_t>(factor);
}

/**
 * A factor which follows the paid dividend rate, see #SHARE_RATE_PRICE_AT_NONE.
 * @param paid Paid dividend rate, in units of 1 / #SHARE_DIVIDEND_UNITS percent.
 * @param at_none Factor at a rate of 0%, in thousandths.
 * @param at_all Factor at a rate of 100%, in thousandths.
 * @return The factor in millionths.
 */
static int64_t ShareRateFactor(uint32_t paid, int64_t at_none, int64_t at_all)
{
	static constexpr int64_t NEUTRAL = int64_t{SHARE_LISTING_DIVIDEND} * SHARE_DIVIDEND_UNITS;
	static constexpr int64_t ALL = int64_t{100} * SHARE_DIVIDEND_UNITS;
	const int64_t rate = std::min<int64_t>(paid, ALL);
	if (rate <= NEUTRAL) return at_none * 1000 + (1000 - at_none) * 1000 * rate / NEUTRAL;
	return 1000000 + (at_all - 1000) * 1000 * (rate - NEUTRAL) / (ALL - NEUTRAL);
}

/**
 * How much the mood of the market and the dividend rate change the earnings part of a price. A higher rate raises the
 * price a little and calms the speculation, both together by no more than #SHARE_RATE_PRICE_LIMIT.
 * @param wave Mood of the whole market.
 * @param mood Speculation in the company.
 * @param bubble Bubble of the company.
 * @param recession Whether the economy is in a recession.
 * @param paid Paid dividend rate, in units of 1 / #SHARE_DIVIDEND_UNITS percent.
 * @return Factor in millionths.
 */
int64_t GetShareRatedMoodFactor(int32_t wave, int32_t mood, int32_t bubble, bool recession, uint32_t paid)
{
	const int64_t without = int64_t{GetShareMoodFactor(wave, mood, bubble, recession)} * 1000;
	const int64_t swing = ShareRateFactor(paid, SHARE_RATE_SPECULATION_AT_NONE, SHARE_RATE_SPECULATION_AT_ALL);
	const uint32_t calmed = GetShareMoodFactor(wave, static_cast<int32_t>(mood * swing / 1000000), static_cast<int32_t>(bubble * swing / 1000000), recession);
	const int64_t factor = int64_t{calmed} * ShareRateFactor(paid, SHARE_RATE_PRICE_AT_NONE, SHARE_RATE_PRICE_AT_ALL) / 1000;
	return Clamp<int64_t>(factor, without * (1000 - SHARE_RATE_PRICE_LIMIT) / 1000, without * (1000 + SHARE_RATE_PRICE_LIMIT) / 1000);
}

/**
 * Change an amount by the mood of the market about a company.
 * @param value The amount.
 * @param c The company.
 * @param paid Paid dividend rate of the company.
 * @param rated Whether the market also takes to the rate, or only the mood counts.
 * @return The changed amount.
 */
static int64_t ScaleByShareMood(int64_t value, const Company *c, uint32_t paid, bool rated)
{
	const bool speculation = _settings_game.economy.share_speculation;
	const int32_t mood = speculation ? c->share_mood : 0;
	const int32_t bubble = speculation ? c->share_bubble : 0;
	const int64_t factor = rated ? GetShareRatedMoodFactor(_share_state.wave, mood, bubble, EconomyIsInRecession(), paid) :
			int64_t{GetShareMoodFactor(_share_state.wave, mood, bubble, EconomyIsInRecession())} * 1000;
	return MulDivShares(value, factor, 1000000, false);
}

/** The parts of the value of a company. */
struct ShareValueParts {
	const Company *c = nullptr; ///< The company.
	int64_t earnings = 0;       ///< Years of expected profit, with the mood of the market.
	int64_t balance = 0;        ///< Money and vehicles less debts, negative when the debts are larger.
	int64_t holdings = 0;       ///< Shares of other companies.
	int64_t pool = 0;           ///< Dividends earned so far in the running quarter, if all shares got them.
	ShareNum loop{1};           ///< How many times its own value counts through companies holding each other; 1 without that.

	/**
	 * What the company is worth, without the dividends of the running quarter. Debts are taken from the earnings and
	 * everything else before the value stops at zero: else money paid into a company which owes more than it has would
	 * not show in its value, and whoever trades around such a payment would take it from the stock market.
	 */
	int64_t Net() const { return Clamp<int64_t>(this->earnings + this->balance + this->holdings, 0, SHARE_MAX_VALUATION); }

	/** What all shares together are worth to the companies holding them. */
	int64_t Whole() const { return Clamp<int64_t>(this->earnings + this->balance + this->holdings + this->pool, 0, SHARE_MAX_VALUATION); }

	/** The part of #Whole which only is the company's own value come back to it through the companies it holds. */
	int64_t Returned() const
	{
		const int64_t whole = this->Whole();
		return whole - static_cast<int64_t>((ShareNum(whole) / this->loop).Round(whole));
	}
};

/**
 * What \a shares of a company are worth to a company holding them: their part of everything. Shares are therefore worth
 * the same whoever holds them, and however they are divided among companies.
 */
static int64_t ShareHoldingValue(const ShareValueParts &target, uint32_t shares)
{
	return MulDivShares(target.Whole(), shares, target.c->shares.Issued(), false);
}

/**
 * Get the equations of a group of companies which hold shares of each other. The last few are kept, as working them out
 * takes long when many companies take part, and one trade looks at the same holdings more than once.
 * @param held Row by row: how many shares of company j company i holds.
 * @param issued Issued shares of each company.
 * @return The equations, valid until four other groups have been asked for.
 */
static const ShareSystem &GetShareSystem(const std::vector<uint32_t> &held, const std::vector<uint32_t> &issued)
{
	struct Entry {
		std::vector<uint32_t> held;
		std::vector<uint32_t> issued;
		std::optional<ShareSystem> system;
	};
	static std::array<Entry, 4> cache;
	static size_t next = 0;

	for (const Entry &e : cache) {
		if (e.system.has_value() && e.held == held && e.issued == issued) return *e.system;
	}
	Entry &e = cache[next];
	next = (next + 1) % cache.size();
	e.system.emplace(held, issued);
	e.held = held;
	e.issued = issued;
	return *e.system;
}

/**
 * Work out the values of a group of companies which hold shares of each other, all at once.
 * @param[in,out] parts All companies looked at; the holdings of those of the group are set.
 * @param group Members of the group.
 * @param outside What the members hold of companies outside the group.
 * @param[out] whole Values of all companies, those of the group are set.
 */
static void SolveShareCircle(std::vector<ShareValueParts> &parts, const std::vector<uint32_t> &group, const std::vector<int64_t> &outside, std::vector<int64_t> &whole)
{
	const size_t n = group.size();
	std::vector<uint32_t> held(n * n, 0), issued(n);
	std::vector<int64_t> own(n); // What each one is worth without the shares of the group, negative when it owes more.
	for (size_t a = 0; a < n; a++) {
		const ShareValueParts &p = parts[group[a]];
		issued[a] = p.c->shares.Issued();
		for (size_t b = 0; b < n; b++) {
			if (a != b) held[a * n + b] = parts[group[b]].c->shares.Get(p.c->index);
		}
		own[a] = p.earnings + p.pool + p.balance + outside[a];
	}
	auto part_of = [&](size_t a, size_t b, const ShareNum &value) {
		return held[a * n + b] == 0 ? ShareNum() : ShareNum(held[a * n + b]) / ShareNum(issued[b]) * value;
	};

	/* A company whose debts are larger than all it holds counts no less than zero. Start as if none had any, and add
	 * those which turn out to be above zero; that only raises the values, so this ends. */
	std::vector<ShareNum> x(n);
	std::vector<bool> above(n, false);
	for (size_t round = 0; round <= n; round++) {
		std::vector<bool> next(n);
		for (size_t a = 0; a < n; a++) {
			ShareNum sum;
			for (size_t b = 0; b < n; b++) sum = sum + part_of(a, b, x[b]);
			next[a] = own[a] >= 0 ? (own[a] > 0 || !sum.IsZero()) : ShareNum(-own[a]) < sum;
		}
		if (next == above) break;
		above = std::move(next);

		std::vector<size_t> members;
		for (size_t a = 0; a < n; a++) {
			if (above[a]) members.push_back(a);
		}
		const size_t m = members.size();
		std::vector<uint32_t> sub_held(m * m), sub_issued(m);
		std::vector<ShareNum> plus(m), minus(m);
		for (size_t i = 0; i < m; i++) {
			const size_t a = members[i];
			sub_issued[i] = issued[a];
			for (size_t j = 0; j < m; j++) sub_held[i * m + j] = held[a * n + members[j]];
			plus[i] = ShareNum(std::max<int64_t>(own[a], 0));
			minus[i] = ShareNum(std::max<int64_t>(-own[a], 0));
		}
		const ShareSystem &system = GetShareSystem(sub_held, sub_issued);
		plus = system.Solve(std::move(plus));
		minus = system.Solve(std::move(minus));
		x.assign(n, ShareNum());
		for (size_t i = 0; i < m; i++) x[members[i]] = plus[i].SubtractOrZero(minus[i]);
	}

	std::vector<int64_t> value(n);
	for (size_t a = 0; a < n; a++) value[a] = static_cast<int64_t>(x[a].Round(SHARE_MAX_VALUATION));
	for (size_t a = 0; a < n; a++) {
		ShareValueParts &p = parts[group[a]];
		if (above[a]) {
			/* Taken from the solution, so that no rounding of the single holdings gets lost. */
			p.holdings = std::max<int64_t>(value[a] - p.earnings - p.pool - p.balance, 0);
		} else {
			int64_t sum = outside[a];
			for (size_t b = 0; b < n; b++) sum = std::min<int64_t>(sum + MulDivShares(value[b], held[a * n + b], issued[b], false), SHARE_MAX_VALUATION);
			p.holdings = sum;
		}
		whole[group[a]] = p.Whole();
	}
}

/**
 * Get the parts of the value of a company, with the shares it holds. Companies may hold shares of each other, so the
 * values of those which hold each other are solved together, after those of the companies below them.
 * @param c The company.
 * @param paid Paid dividend rate of this company to count with.
 * @param rated Whether the market takes to the dividend rates, see #GetShareRatedMoodFactor.
 * @return The parts.
 */
static ShareValueParts GetShareValueParts(const Company *c, uint32_t paid, bool rated = true)
{
	const SharePropertyValues property = GetSharePropertyValues();
	std::vector<ShareValueParts> parts;
	std::array<uint32_t, MAX_COMPANIES> slot;
	slot.fill(UINT32_MAX);
	auto add = [&](const Company *company, uint32_t rate) {
		ShareValueParts p;
		p.c = company;
		p.earnings = ScaleByShareMood(ShareEarningsValue(GetShareExpectedProfit(company)), company, rate, rated);
		p.balance = ClampAmount(GetShareBalance(company, rate, property));
		p.pool = GetShareDividendPool(company, rate);
		slot[company->index.base()] = static_cast<uint32_t>(parts.size());
		parts.push_back(p);
	};

	add(c, paid);
	std::vector<std::vector<uint32_t>> holds; // Indices of the companies each one holds shares of.
	for (size_t i = 0; i < parts.size(); i++) {
		const CompanyID holder = parts[i].c->index;
		holds.emplace_back();
		for (const Company *co : Company::Iterate()) {
			if (co->index == holder || co->shares.Get(holder) == 0) continue;
			if (slot[co->index.base()] == UINT32_MAX) add(co, co->dividend_paid);
			holds[i].push_back(slot[co->index.base()]);
		}
	}

	std::vector<int64_t> whole(parts.size(), 0);
	std::vector<uint32_t> group_of(parts.size(), UINT32_MAX);
	const std::vector<std::vector<uint32_t>> groups = FindShareGroups(holds);
	for (uint32_t g = 0; g < groups.size(); g++) {
		const std::vector<uint32_t> &group = groups[g];
		for (uint32_t i : group) group_of[i] = g;

		std::vector<int64_t> outside(group.size(), 0);
		for (size_t a = 0; a < group.size(); a++) {
			const CompanyID holder = parts[group[a]].c->index;
			for (uint32_t t : holds[group[a]]) {
				if (group_of[t] == g) continue;
				const Company *target = parts[t].c;
				outside[a] = std::min<int64_t>(outside[a] + MulDivShares(whole[t], target->shares.Get(holder), target->shares.Issued(), false), SHARE_MAX_VALUATION);
			}
		}

		if (group.size() == 1) {
			parts[group[0]].holdings = outside[0];
			whole[group[0]] = parts[group[0]].Whole();
			continue;
		}
		SolveShareCircle(parts, group, outside, whole);

		/* Groups are sorted, so the company asked for comes first in its own. */
		if (group.front() != 0) continue;
		const size_t n = group.size();
		std::vector<uint32_t> held(n * n, 0), issued(n);
		for (size_t a = 0; a < n; a++) {
			const CompanyID holder = parts[group[a]].c->index;
			issued[a] = parts[group[a]].c->shares.Issued();
			for (size_t b = 0; b < n; b++) {
				if (a != b) held[a * n + b] = parts[group[b]].c->shares.Get(holder);
			}
		}
		std::vector<ShareNum> one(n);
		one[0] = ShareNum(1);
		parts[0].loop = GetShareSystem(held, issued).Solve(std::move(one))[0];
	}
	return parts.front();
}

/**
 * What a company is worth as far as the stock market pays for it in a sale or for new shares.
 * The market pays for what is there once the shares have changed hands or are issued, and not for the company's own
 * value coming back to it: where companies hold each other, a little money would otherwise count many times and be paid
 * out as if it were there. Without such circles this is the value as it is now.
 *
 * Its own money counts as it is now, only the shares it holds are worked out again.
 * @param c The company whose shares are paid for.
 * @param paid Paid dividend rate to count with.
 * @param now Its parts before the change.
 * @param change The change of the register of the company.
 * @param rated Whether \a now counts with the dividend rates, see #GetShareValueParts.
 * @return The value, at most the one of now.
 */
template <typename Tchange>
static int64_t GetShareSaleValue(const Company *c, uint32_t paid, ShareValueParts now, Tchange change, bool rated = true)
{
	ShareRegister &reg = Company::Get(c->index)->shares;
	const ShareRegister saved = reg;
	change(reg);
	const ShareValueParts after = GetShareValueParts(c, paid, rated);
	reg = saved;
	now.holdings = std::min(now.holdings, after.holdings);
	/* The earnings are not money which could count many times, they are not lowered by this. */
	return std::max<int64_t>(now.Net() - after.Returned(), std::min(now.earnings, now.Net()));
}

/** What shares of a company are worth to another company holding them, see #ShareHoldingValue. */
Money GetShareHoldingValue(const Company *c, uint32_t shares)
{
	return ShareHoldingValue(GetShareValueParts(c, c->dividend_paid), shares);
}

/**
 * Valuation of a company: what it is worth to investors right now. Everybody trades at it, the company itself and its
 * parents too.
 * @param c The company.
 * @param paid Paid dividend rate to count with.
 * @return The valuation.
 */
Money GetShareValuation(const Company *c, uint32_t paid)
{
	return ClampValuation(GetShareValueParts(c, paid).Net());
}

/** Valuation of a company at its paid dividend rate. */
Money GetShareValuation(const Company *c)
{
	return GetShareValuation(c, c->dividend_paid);
}

/**
 * What has been bought and sold lately which still moves the price of a company, see #ShareTradeValue.
 * @param c The company.
 * @return Shares bought less shares sold, at most half of the issued ones in either direction.
 */
int64_t GetShareMomentum(const Company *c)
{
	const int64_t limit = c->shares.Issued() / 2;
	return Clamp<int64_t>(c->share_momentum, -limit, limit);
}

/**
 * Count a trade with the stock market.
 * @param company Company whose shares were traded.
 * @param shares Shares the market sold, negative for shares it took.
 */
void RecordShareMarketTrade(CompanyID company, int64_t shares)
{
	Company *c = Company::Get(company);
	const int64_t limit = c->shares.Issued() / 2;
	c->share_momentum = Clamp<int64_t>(GetShareMomentum(c) + shares, -limit, limit);
}

/**
 * Valuation which the price of a forced purchase is based on: with the highest earnings of the current price and of the
 * figures of the last two years. Neither bad figures shortly before nor a bad mood of the market make the other holders'
 * shares cheaper. Money and property are counted as they are now.
 * @param c The company.
 * @return The valuation.
 */
Money GetSharePrivatisationValuation(const Company *c)
{
	ShareValueParts parts = GetShareValueParts(c, c->dividend_paid);
	parts.earnings = std::max<int64_t>(parts.earnings, ClampAmount(GetShareBaseValuation(c)));
	for (const ShareMonth &month : c->share_history) parts.earnings = std::max(parts.earnings, ClampAmount(month.base));
	return ClampValuation(parts.Net());
}

/**
 * Value of shares at the price of now, without the difference between buying and selling and without what trades of late
 * ask on top or take off, see #ShareTradeValue. Only for display, trades are priced by the whole block of shares.
 * @param c The company.
 * @param count Number of shares to give the price of, at most #SHARES_MAX_ISSUED.
 * @return The price.
 */
Money GetSharePrice(const Company *c, uint32_t count)
{
	const SharePropertyScope property;
	const int64_t issued = c->shares.Issued();
	return MulDivShares(static_cast<int64_t>(GetShareValuation(c)), count, issued, false);
}

/**
 * Part of the money of a company which belongs to the stock market, with the shares the market holds itself and with
 * those of the companies which hold shares of it.
 * @param company The company.
 * @return The part, in units of 1 / #SHARE_CLAIM_UNITS.
 */
uint32_t GetShareMarketClaim(CompanyID company)
{
	if (!Company::IsValidID(company)) return 0;

	/* The company and every company which holds shares of it, directly or through others. */
	std::vector<const Company *> companies{Company::Get(company)};
	std::array<uint32_t, MAX_COMPANIES> slot;
	slot.fill(UINT32_MAX);
	slot[company.base()] = 0;
	std::vector<std::vector<uint32_t>> holders; // Indices of the companies holding shares of each one.
	for (size_t i = 0; i < companies.size(); i++) {
		holders.emplace_back();
		for (const ShareHolding &h : companies[i]->shares.Holdings()) {
			if (h.holder == companies[i]->index || h.holder == SHARE_HOLDER_MARKET || !Company::IsValidID(h.holder)) continue;
			if (slot[h.holder.base()] == UINT32_MAX) {
				slot[h.holder.base()] = static_cast<uint32_t>(companies.size());
				companies.push_back(Company::Get(h.holder));
			}
			holders[i].push_back(slot[h.holder.base()]);
		}
	}

	/* The part of a company follows from the parts of its holders, which therefore come first. */
	std::vector<uint32_t> claims(companies.size(), 0);
	std::vector<uint32_t> group_of(companies.size(), UINT32_MAX);
	const std::vector<std::vector<uint32_t>> groups = FindShareGroups(holders);
	for (uint32_t g = 0; g < groups.size(); g++) {
		const std::vector<uint32_t> &group = groups[g];
		for (uint32_t i : group) group_of[i] = g;

		if (group.size() == 1) {
			const Company *c = companies[group[0]];
			uint64_t sum = 0;
			for (const ShareHolding &h : c->shares.Holdings()) {
				if (h.holder == c->index) continue;
				uint32_t of_holder = 0;
				if (h.holder == SHARE_HOLDER_MARKET) {
					of_holder = SHARE_CLAIM_UNITS;
				} else if (Company::IsValidID(h.holder)) {
					of_holder = claims[slot[h.holder.base()]];
				}
				sum += MulDivShares(of_holder, h.shares, c->shares.Issued(), false);
			}
			claims[group[0]] = static_cast<uint32_t>(std::min<uint64_t>(sum, SHARE_CLAIM_UNITS));
			continue;
		}

		const size_t n = group.size();
		std::vector<uint32_t> held(n * n, 0), issued(n);
		std::vector<ShareNum> direct(n);
		for (size_t b = 0; b < n; b++) {
			const Company *c = companies[group[b]];
			issued[b] = c->shares.Issued();
			for (size_t a = 0; a < n; a++) {
				if (a != b) held[a * n + b] = c->shares.Get(companies[group[a]]->index);
			}
			for (const ShareHolding &h : c->shares.Holdings()) {
				uint32_t of_holder = 0;
				if (h.holder == SHARE_HOLDER_MARKET) {
					of_holder = SHARE_CLAIM_UNITS;
				} else if (h.holder != c->index && Company::IsValidID(h.holder) && group_of[slot[h.holder.base()]] != g) {
					of_holder = claims[slot[h.holder.base()]];
				}
				if (of_holder != 0) direct[b] = direct[b] + ShareNum(of_holder) * ShareNum(h.shares) / ShareNum(issued[b]);
			}
		}
		const std::vector<ShareNum> solved = GetShareSystem(held, issued).SolveTransposed(std::move(direct));
		for (size_t b = 0; b < n; b++) claims[group[b]] = static_cast<uint32_t>(solved[b].Round(SHARE_CLAIM_UNITS));
	}
	return claims.front();
}

/**
 * Money the market gets when a company passes money on to somebody of whom a smaller part belongs to the market. With it
 * the market owns as much as before: payment * (1 - from) = amount * (from - to).
 * @param amount Money which leaves the company.
 * @param from Part of the market in the paying company, see #GetShareMarketClaim.
 * @param to Part of the market in the receiver, #SHARE_CLAIM_UNITS for the market itself.
 * @return The payment on top of the amount, or nothing when no payment could make up for it.
 */
std::optional<Money> GetShareMarketPayment(Money amount, uint32_t from, uint32_t to)
{
	if (amount <= 0 || from <= to) return Money{0};
	if (from >= SHARE_CLAIM_UNITS) return std::nullopt;
	return Money{MulDivShares(static_cast<int64_t>(amount), from - to, SHARE_CLAIM_UNITS - from, true)};
}

/** #GetShareMarketPayment for a transfer of money between two companies. */
std::optional<Money> GetShareTransferPayment(CompanyID from, CompanyID to, Money amount)
{
	if (!_settings_game.economy.allow_shares) return Money{0};
	return GetShareMarketPayment(amount, GetShareMarketClaim(from), GetShareMarketClaim(to));
}

/**
 * Money the market gets when a company buys its own shares: they are not worth anything to the company, so all of the
 * price leaves it.
 * @param target The company buying its own shares.
 * @param amount The price.
 * @param seller Holder of the shares.
 * @param shares Number of shares.
 * @return The payment on top of the price, or nothing when it cannot be made up for.
 */
std::optional<Money> GetShareBuybackPayment(const Company *target, Money amount, CompanyID seller, uint32_t shares)
{
	/* The part of the market in the company once the shares are its own, which it has to make up for. */
	ShareRegister &reg = Company::Get(target->index)->shares;
	const ShareRegister saved = reg;
	reg.Move(seller, target->index, shares);
	const uint32_t claim = GetShareMarketClaim(target->index);
	reg = saved;
	return GetShareMarketPayment(amount, claim, 0);
}

/**
 * #GetShareMarketClaim as it will be after some shares of a company have changed hands. Where companies hold each
 * other this differs from the claim before, also for the companies which do not take part.
 */
static std::pair<uint32_t, uint32_t> GetShareMarketClaimsAfter(const Company *target, CompanyID buyer, CompanyID seller, uint32_t shares)
{
	ShareRegister &reg = Company::Get(target->index)->shares;
	if (!reg.Move(seller, buyer, shares)) return {GetShareMarketClaim(buyer), GetShareMarketClaim(seller)};
	const std::pair<uint32_t, uint32_t> claims{GetShareMarketClaim(buyer), GetShareMarketClaim(seller)};
	reg.Move(buyer, seller, shares);
	return claims;
}

/**
 * What the market gets from a sale of shares between two companies. A price which is not what the shares are worth to
 * their holder moves money from one company to the other.
 * @param target Company whose shares are sold.
 * @param buyer Buying company.
 * @param seller Selling company.
 * @param shares Number of shares.
 * @param price Price of all of them.
 * @return The payments of both, or nothing when one of them cannot make up for it.
 */
std::optional<ShareTradePayments> GetShareTradePayments(const Company *target, CompanyID buyer, CompanyID seller, uint32_t shares, Money price)
{
	const SharePropertyScope property;
	ShareTradePayments payments;
	const Money value = GetShareHoldingValue(target, shares);
	/* The parts of the market once the shares have moved; together with the price they make the market whole. */
	const auto [buyer_claim, seller_claim] = GetShareMarketClaimsAfter(target, buyer, seller, shares);

	if (target->index == seller) {
		/* Own shares are worth something once another company holds them. Its price reaches the issuer, whose other
		 * holders include the market, so only what the price is above that and above what the issuer's part of the
		 * market gets back has to be paid. */
		int64_t need = 0;
		if (price > value) need = MulDivShares(static_cast<int64_t>(price - value), buyer_claim, SHARE_CLAIM_UNITS, true);
		need -= MulDivShares(static_cast<int64_t>(price), seller_claim, SHARE_CLAIM_UNITS, false);
		if (need > 0) {
			if (buyer_claim >= SHARE_CLAIM_UNITS) return std::nullopt;
			payments.buyer = MulDivShares(need, SHARE_CLAIM_UNITS, SHARE_CLAIM_UNITS - buyer_claim, true);
		}
		return payments;
	}

	const std::optional<Money> of_buyer = target->index == buyer ?
			GetShareBuybackPayment(target, price, seller, shares) :
			GetShareMarketPayment(price - value, buyer_claim, seller_claim);
	/* Shares given back to their issuer become its own ones, of which the market has no part. */
	const std::optional<Money> of_seller = GetShareMarketPayment(value - price, seller_claim, target->index == buyer ? 0 : buyer_claim);
	if (!of_buyer.has_value() || !of_seller.has_value()) return std::nullopt;
	payments.buyer = *of_buyer;
	payments.seller = *of_seller;
	return payments;
}

/**
 * Money a company gets for new shares: what each share is worth now, so that neither the old holders nor the market
 * lose anything. Where companies hold each other, the new shares thin the circle out, and the price counts with that.
 * New shares have no difference between buying and selling, so the dividend rate cannot raise this price, only lower
 * it: else issuing at a high rate and buying back at a low one would pay.
 * @param c The company.
 * @param shares Number of new shares.
 * @param holder Who gets them.
 * @return The money, rounded down for the market so that issuing in pieces does not bring more.
 */
Money GetShareIssueProceeds(const Company *c, uint32_t shares, CompanyID holder)
{
	const SharePropertyScope property;
	const uint32_t issued = c->shares.Issued();
	const int64_t pool = GetShareDividendPool(c, c->dividend_paid);
	int64_t owed_after = 0;
	auto value = [&](bool rated) {
		const ShareValueParts parts = GetShareValueParts(c, c->dividend_paid, rated);
		const int64_t after = GetShareSaleValue(c, c->dividend_paid, parts, [&](ShareRegister &reg) {
			reg.Issue(holder, shares);
			owed_after = GetShareDividendOwed(c, pool);
		}, rated);
		return ClampValuation(after);
	};
	Money valuation = std::min(value(true), value(false));
	/* A company pays at least what it would pay the market: where companies hold each other the price above can be a
	 * little less, which the other holders would lose. */
	if (holder != SHARE_HOLDER_MARKET) valuation = std::max(valuation, GetShareValuation(c));
	/* The new shares get dividends for the running quarter as well, so the company owes more afterwards. */
	const int64_t owed_more = owed_after - GetShareDividendOwed(c, pool);
	/* Rounded against a company which buys them itself. */
	return ShareIssueProceeds(valuation, issued, shares, holder != SHARE_HOLDER_MARKET) +
			GetShareAccruedDividend(c, shares, c->dividend_paid) + Money{std::max<int64_t>(owed_more, 0)};
}

/**
 * Value of a block of shares traded with the market. Each share is worth the same part of the valuation. What has been
 * bought and sold lately makes it worse for those who go on: after buying, buyers pay more, one issued share's part of
 * the price more for every share bought; after selling, sellers get less in the same way. The market never offers a
 * price better than the value, to nobody: else a price moved by one company could be taken advantage of by another, or
 * by the same one later, with the money of the owners of the market. A block pays the average over its shares, so that
 * splitting it changes nothing.
 * @param valuation Valuation of the company.
 * @param issued Issued shares of the company.
 * @param momentum Shares bought less shares sold lately, see #GetShareMomentum.
 * @param change Shares of the block: positive when bought, negative when sold. At most \a issued.
 * @param round_up Round up instead of down.
 * @return The value of the block.
 */
static int64_t ShareTradeValue(Money valuation, uint32_t issued, int64_t momentum, int64_t change, bool round_up)
{
	const int64_t n = issued;
	assert(std::abs(change) <= n && issued <= SHARES_MAX_ISSUED);
	/* Twice the sum over the block of issued shares plus the part of the momentum which counts against the trader. */
	int64_t weight = 2 * n * std::abs(change);
	if (change > 0) {
		const int64_t before = std::max<int64_t>(momentum, 0);
		const int64_t after = std::max<int64_t>(momentum + change, 0);
		weight += after * after - before * before;
	} else {
		const int64_t before = std::min<int64_t>(momentum, 0);
		const int64_t after = std::min<int64_t>(momentum + change, 0);
		weight -= after * after - before * before;
	}
	assert(weight >= 0);
	return MulDivShares(static_cast<int64_t>(valuation), weight, 2 * n * n, round_up);
}

/**
 * Price of buying shares from the market.
 * @param valuation Valuation of the company.
 * @param issued Issued shares of the company.
 * @param momentum Shares bought less shares sold lately.
 * @param shares Shares to buy, at most those the market holds.
 * @return The price of all shares together.
 */
Money ShareMarketBuyCost(Money valuation, uint32_t issued, int64_t momentum, uint32_t shares)
{
	const int64_t value = ShareTradeValue(valuation, issued, momentum, shares, true);
	return MulDivShares(value, 1000 + SHARE_PRICE_SPREAD, 1000, true);
}

/**
 * Money received for selling shares to the market.
 * @param valuation Valuation of the company.
 * @param issued Issued shares of the company.
 * @param momentum Shares bought less shares sold lately.
 * @param shares Shares to sell, at most those the market does not hold.
 * @return The money for all shares together.
 */
Money ShareMarketSellProceeds(Money valuation, uint32_t issued, int64_t momentum, uint32_t shares)
{
	const int64_t value = ShareTradeValue(valuation, issued, momentum, -static_cast<int64_t>(shares), false);
	return MulDivShares(value, 1000 - SHARE_PRICE_SPREAD, 1000, false);
}

/**
 * Value of new shares: what a share is worth, without what trades of late add to the price and without the difference
 * between buying and selling.
 * @param valuation Valuation of the company.
 * @param issued Issued shares before.
 * @param shares Number of new shares.
 * @param round_up Round up instead of down.
 * @return The value of all new shares together.
 */
Money ShareIssueProceeds(Money valuation, uint32_t issued, uint32_t shares, bool round_up)
{
	return MulDivShares(static_cast<int64_t>(valuation), shares, issued, round_up);
}

/**
 * Dividend which shares have earned so far in the running quarter. The market adds it to every price, or buying just
 * before the end of a quarter and selling right after it would pay.
 * @param c Company whose shares are traded.
 * @param shares Number of shares.
 * @param paid Paid dividend rate, in units of 1 / #SHARE_DIVIDEND_UNITS percent.
 * @return The money.
 */
Money GetShareAccruedDividend(const Company *c, uint32_t shares, uint32_t paid)
{
	return MulDivShares(GetShareDividendPool(c, paid), shares, c->shares.Issued(), false);
}

/**
 * Money to pay for buying shares from the market.
 * @param c Company whose shares are bought.
 * @param shares Shares to buy, at most those the market holds.
 * @return The money.
 */
Money GetShareBuyCost(const Company *c, uint32_t shares)
{
	const Money price = ShareMarketBuyCost(GetShareValuation(c), c->shares.Issued(), GetShareMomentum(c), shares);
	return AddShareBuyPremium(price, c->dividend_paid) + GetShareAccruedDividend(c, shares, c->dividend_paid);
}

/**
 * What the market asks on top when somebody buys from it: a tenth of the dividend rate, so up to 10%. Only buyers pay
 * it.
 * @param price Price without it.
 * @param paid Paid dividend rate, in units of 1 / #SHARE_DIVIDEND_UNITS percent.
 * @return The price with it, rounded up.
 */
Money AddShareBuyPremium(Money price, uint32_t paid)
{
	static constexpr int64_t TENFOLD = int64_t{1000} * SHARE_DIVIDEND_UNITS;
	return MulDivShares(static_cast<int64_t>(price), TENFOLD + std::min<uint32_t>(paid, 100 * SHARE_DIVIDEND_UNITS), TENFOLD, true);
}

/** Valuation which a company buying its own shares pays at least: the rate can raise it, not lower it. */
static Money GetShareBuybackValuation(const Company *c)
{
	return std::max(GetShareValuation(c), ClampValuation(GetShareValueParts(c, c->dividend_paid, false).Net()));
}

/**
 * Money a company has to pay for buying shares from the market: the price, and for its own shares also the part of the
 * market in the money which leaves it with that. Its own shares never cost less than new ones bring, see
 * #GetShareIssueProceeds, or a company could gain by issuing shares and buying them back, as often as it likes.
 * @param c Company whose shares are bought.
 * @param buyer Buying company.
 * @param shares Shares to buy, at most those the market holds.
 * @return The money, or nothing when the part of the market cannot be made up for.
 */
std::optional<Money> GetShareBuyTotal(const Company *c, CompanyID buyer, uint32_t shares)
{
	const SharePropertyScope property;
	Money cost = GetShareBuyCost(c, shares);
	if (c->index != buyer) return cost;
	const Money least = ShareIssueProceeds(GetShareBuybackValuation(c), c->shares.Issued(), shares, true);
	cost = std::max(cost, AddShareBuyPremium(least, c->dividend_paid) + GetShareAccruedDividend(c, shares, c->dividend_paid));
	const std::optional<Money> payment = GetShareBuybackPayment(c, cost, SHARE_HOLDER_MARKET, shares);
	if (!payment.has_value()) return std::nullopt;
	return cost + *payment;
}

/**
 * Money received for selling shares to the market, see #GetShareSaleValue.
 * @param c Company whose shares are sold.
 * @param seller Company selling them, \a c itself for its own shares.
 * @param shares Shares to sell, at most those the market does not hold.
 * @param paid Paid dividend rate to count with.
 * @return The money.
 */
Money GetShareSaleProceeds(const Company *c, CompanyID seller, uint32_t shares, uint32_t paid)
{
	const SharePropertyScope property;
	const ShareValueParts parts = GetShareValueParts(c, paid);
	const int64_t value = GetShareSaleValue(c, paid, parts, [&](ShareRegister &reg) {
		/* Nothing moves when the seller has not got that many, as in a mere quotation. */
		if (seller != c->index && Company::IsValidID(seller)) reg.Move(seller, SHARE_HOLDER_MARKET, shares);
	});
	const Money valuation = ClampValuation(value);
	return ShareMarketSellProceeds(valuation, c->shares.Issued(), GetShareMomentum(c), shares) +
			GetShareAccruedDividend(c, shares, paid);
}

/** Money received for selling shares to the market at the paid dividend rate of now. */
Money GetShareSaleProceeds(const Company *c, CompanyID seller, uint32_t shares)
{
	return GetShareSaleProceeds(c, seller, shares, c->dividend_paid);
}

/** Smallest block used to compare a price per share with the market, so that rounding of whole money units does not matter. */
static uint32_t GetSharePriceBlock(uint32_t issued)
{
	return std::max<uint32_t>(issued / 100, 1);
}

/**
 * How many shares the market is willing to sell at a fixed price per share.
 * The market sells as long as the last block of one hundredth of the shares is not worth more.
 * @param valuation Valuation of the company.
 * @param issued Issued shares of the company.
 * @param momentum Shares bought less shares sold lately.
 * @param market_shares Shares of the company the market holds.
 * @param price Offered price per share.
 * @param paid Paid dividend rate, see #AddShareBuyPremium.
 * @return Number of shares.
 */
uint32_t ShareMarketSharesForPrice(Money valuation, uint32_t issued, int64_t momentum, uint32_t market_shares, Money price, uint32_t paid)
{
	const uint32_t block = GetSharePriceBlock(issued);
	/* The price of the next share only rises while the market sells, so search for the last acceptable one. */
	uint32_t low = 0;
	uint32_t high = market_shares;
	while (low < high) {
		const uint32_t middle = low + (high - low + 1) / 2;
		const uint32_t before = middle > block ? middle - block : 0;
		if (AddShareBuyPremium(ShareMarketBuyCost(valuation, issued, momentum + before, block), paid) <= price * block) {
			low = middle;
		} else {
			high = middle - 1;
		}
	}
	return low;
}

/**
 * Lowest price per share of a tender offer which takes a company private: the average price of buying all shares
 * the market holds. Anything lower would let a company squeeze out holders cheaply and go public again at a profit.
 * @param valuation Valuation of the company.
 * @param issued Issued shares of the company.
 * @param momentum Shares bought less shares sold lately.
 * @param market_shares Shares of the company the market holds.
 * @param paid Paid dividend rate, see #AddShareBuyPremium.
 * @return Price per share.
 */
Money ShareMinimumPrivatisationPrice(Money valuation, uint32_t issued, int64_t momentum, uint32_t market_shares, uint32_t paid)
{
	const uint32_t shares = std::max(market_shares, GetSharePriceBlock(issued));
	const int64_t all = static_cast<int64_t>(AddShareBuyPremium(ShareMarketBuyCost(valuation, issued, momentum, shares), paid));
	return (all + shares - 1) / shares;
}

/**
 * Lowest price per share of a tender offer which takes a company private now: the average price of buying all shares
 * the market holds, with the dividend they have earned so far, which the market would be paid on top. Shares sold
 * lately do not make it cheaper.
 * @param c The company.
 * @param market_shares Shares of the company the market holds.
 * @return Price per share.
 */
Money GetShareMinimumPrivatisationPrice(const Company *c, uint32_t market_shares)
{
	return ShareMinimumPrivatisationPrice(GetSharePrivatisationValuation(c), c->shares.Issued(), std::max<int64_t>(GetShareMomentum(c), 0), market_shares, c->dividend_paid) +
			Money{MulDivShares(GetShareDividendPool(c, c->dividend_paid), 1, c->shares.Issued(), true)};
}

/**
 * Add the month which ends now to the figures of all companies. Called before the figures of a quarter are closed.
 */
void RecordShareMonths()
{
	for (Company *c : Company::Iterate()) {
		ShareMonth month;
		month.income = c->cur_economy.income - c->share_seen_income;
		month.expenses = c->cur_economy.expenses - c->share_seen_expenses;
		c->share_seen_income = c->cur_economy.income;
		c->share_seen_expenses = c->cur_economy.expenses;

		c->share_history.insert(c->share_history.begin(), month);
		if (c->share_history.size() > SHARE_HISTORY_MONTHS) c->share_history.resize(SHARE_HISTORY_MONTHS);
		c->share_history.front().base = GetShareBaseValuation(c);
	}
}

/**
 * Make up the monthly figures of a company from its completed quarters, for games which did not record them.
 * @param c The company.
 */
void InitShareHistory(Company *c)
{
	const uint months = std::min<uint>(c->num_valid_stat_ent * 3, SHARE_HISTORY_MONTHS);
	c->share_history.assign(months, {});
	for (uint i = 0; i < months; i++) {
		const CompanyEconomyEntry &quarter = c->old_economy[i / 3];
		/* The rest of the division goes to the newest month of the quarter, so that the sums stay exact. */
		auto third = [i](Money amount) -> Money {
			const int64_t value = static_cast<int64_t>(amount);
			return value / 3 + (i % 3 == 0 ? value % 3 : 0);
		};
		c->share_history[i].income = third(quarter.income);
		c->share_history[i].expenses = third(quarter.expenses);
	}
	/* The part of the current quarter which has passed is left out. */
	c->share_seen_income = c->cur_economy.income;
	c->share_seen_expenses = c->cur_economy.expenses;

	const Money base = GetShareBaseValuation(c);
	for (ShareMonth &month : c->share_history) month.base = base;
}

/**
 * Move the paid dividend rate towards the target of the company by one month. It rises by 0 to #SHARE_DIVIDEND_RAISE
 * points, however far away the target is, and it falls by 2% of the difference.
 * @param paid Rate so far, in units of 1 / #SHARE_DIVIDEND_UNITS percent.
 * @param target Target percentage.
 * @param random Random number, only used while the rate rises.
 * @return The new rate.
 */
uint32_t StepShareDividend(uint32_t paid, uint8_t target, uint32_t random)
{
	const int64_t difference = static_cast<int64_t>(target) * SHARE_DIVIDEND_UNITS - paid;
	if (difference > 0) {
		const int64_t step = static_cast<int64_t>(random % (SHARE_DIVIDEND_RAISE + 1)) * SHARE_DIVIDEND_UNITS;
		return static_cast<uint32_t>(paid + std::min(step, difference));
	}
	/* Round away from zero, so that the target is reached in the end. */
	const int64_t step = (difference * 2 - 99) / 100;
	return static_cast<uint32_t>(paid + step);
}

/**
 * Move a random walk by one month. The change is a part of the level, 1000 + \a value, up and down with the same size
 * and chance. The expected level after any time is therefore the level now, so that neither a low nor a high price says
 * anything about the next one.
 * @param value Value so far, around 0.
 * @param step Largest random change, in thousandths of the level.
 * @param low Lowest value.
 * @param high Highest value.
 * @param random Random number.
 * @return The new value.
 */
int32_t StepShareWalk(int32_t value, int32_t step, int32_t low, int32_t high, uint32_t random)
{
	const int32_t change = static_cast<int32_t>(random % (2 * step + 1)) - step;
	/* The division rounds towards 0, so a rise and a fall of the same size stay equal. */
	return Clamp<int32_t>(value + (1000 + value) * change / 1000, low, high);
}

/**
 * Move the speculation in a company by one month. Besides its random walk there are rare sudden jumps, and bubbles
 * which grow by a fifth with every month until they burst, one month in six on average. In both the expected change is
 * zero, so joining a bubble or buying after a crash gains nothing on average.
 * @param[in,out] mood Random walk.
 * @param[in,out] bubble Current bubble.
 * @param random_walk Random number for the walk.
 * @param random_event Random number for jumps and bubbles.
 */
void StepShareMood(int32_t &mood, int32_t &bubble, uint32_t random_walk, uint32_t random_event)
{
	mood = StepShareWalk(mood, SHARE_MOOD_STEP, SHARE_MOOD_LOW, SHARE_MOOD_HIGH, random_walk);

	/* One chance in 1200, which is divisible by 6. */
	const uint32_t roll = random_event % 1200;
	if (bubble > 0) {
		bubble = roll % 6 == 0 ? 0 : bubble + bubble / 5;
		/* A bubble which gets this large stays, and then only moves with the random walk. */
		if (bubble > SHARE_BUBBLE_MAX) {
			mood = std::min(mood + bubble, SHARE_MOOD_HIGH);
			bubble = 0;
		}
		return;
	}
	/* Jumps and bubbles which would hit a limit are left out, so that the expected change stays zero. */
	const int32_t jump = (1000 + mood) * SHARE_JUMP / 1000;
	if (roll < 5) {
		if (mood - SHARE_BUBBLE_START < SHARE_MOOD_LOW) return;
		bubble = SHARE_BUBBLE_START;
		mood -= SHARE_BUBBLE_START;
	} else if (roll < 15) {
		if (mood - jump < SHARE_MOOD_LOW || mood + jump > SHARE_MOOD_HIGH) return;
		if (roll < 10) {
			mood += jump;
		} else {
			mood -= jump;
		}
	}
}

/** Months of inflow which the market starts with. */
static constexpr uint SHARE_MARKET_SEED_MONTHS = 60;

/** Give the market its starting money, once per game. */
void SeedShareMarket()
{
	const uint64_t population = GetWorldPopulation();
	if (!_settings_game.economy.allow_shares || _share_state.market_seeded || population == 0) return;

	_share_state.market_cash += ShareMarketInflow(population, _economy.inflation_prices) * SHARE_MARKET_SEED_MONTHS;
	_share_state.market_seeded = true;
}

/**
 * Money the market receives in a month.
 * @param population Inhabitants of all towns.
 * @param inflation Price inflation as 16.16 fixed point value.
 * @return The money.
 */
Money ShareMarketInflow(uint64_t population, uint64_t inflation)
{
	population = std::min<uint64_t>(population, 1000000000);
	inflation = std::min<uint64_t>(inflation, 1 << 30);
	return static_cast<int64_t>((population * SHARE_MARKET_INFLOW_PER_PERSON * inflation) >> 16);
}

/**
 * Determine what the offering company of a tender offer can get without the other companies doing anything.
 * @param tender The tender offer.
 * @param funds Money the offering company may use, see #GetShareFunds.
 * @return The planned purchases.
 */
TenderSettlement PlanTenderSettlement(const ShareTender &tender, Money funds)
{
	TenderSettlement plan;
	/* The offering company may have got other shareholders since it made the offer. */
	if (!CanPayOutShareFunds(tender.offerer)) return plan;
	const Company *target = Company::Get(tender.target);
	const Money valuation = GetShareValuation(target);
	const uint32_t issued = target->shares.Issued();
	const uint32_t held = target->shares.Get(tender.offerer);
	const uint32_t market_shares = target->shares.Get(SHARE_HOLDER_MARKET);

	/* The dividend earned so far is part of what the market asks. */
	const Money accrued = GetShareAccruedDividend(target, issued, target->dividend_paid);
	const Money for_shares = tender.price - Money{MulDivShares(static_cast<int64_t>(accrued), 1, issued, true)};
	uint32_t shares = for_shares > 0 ? ShareMarketSharesForPrice(valuation, issued, GetShareMomentum(target), market_shares, for_shares, target->dividend_paid) : 0;
	const int64_t affordable = std::max<int64_t>(static_cast<int64_t>(funds), 0) / static_cast<int64_t>(tender.price);
	shares = static_cast<uint32_t>(std::min<int64_t>(shares, affordable));
	/* A company pays for its own shares at least what they are worth, see #GetShareBuyTotal. */
	if (tender.offerer == tender.target) {
		const Money least = AddShareBuyPremium(GetShareBuybackValuation(target), target->dividend_paid) + accrued;
		if (tender.price < Money{MulDivShares(static_cast<int64_t>(least), 1, issued, true)}) shares = 0;
	}
	if (!CanReceiveShares(tender.offerer, SHARE_HOLDER_MARKET, tender.target, shares)) {
		shares = std::min(shares, issued / 2 > held ? issued / 2 - held : 0);
		if (!CanReceiveShares(tender.offerer, SHARE_HOLDER_MARKET, tender.target, shares)) shares = 0;
	}

	/* Buying its own shares, the company also pays the market for its part of the money which leaves. */
	const bool own = tender.offerer == tender.target;
	auto buyback = [&](uint32_t count) -> std::optional<Money> {
		if (!own || count == 0) return Money{0};
		return GetShareBuybackPayment(target, tender.price * count, SHARE_HOLDER_MARKET, count);
	};
	if (own) {
		uint32_t low = 0;
		uint32_t high = shares;
		while (low < high) {
			const uint32_t middle = low + (high - low + 1) / 2;
			const std::optional<Money> payment = buyback(middle);
			if (payment.has_value() && tender.price * middle + *payment <= funds) {
				low = middle;
			} else {
				high = middle - 1;
			}
		}
		shares = low;
	}

	plan.market_shares = shares;
	plan.cost = tender.price * shares;
	plan.market_payment = buyback(shares).value_or(0);

	if (tender.go_private && IsShareTwoThirds(held + shares, issued) &&
			tender.price >= GetShareMinimumPrivatisationPrice(target, tender.market_float) &&
			CanSqueezeOutShares(tender.offerer, tender.target) &&
			/* Without giving money, the offering company cannot name a price which other companies then get. */
			(_settings_game.economy.give_money || !HasOtherCompanyShareholders(target, tender.offerer))) {
		/* The shares a company holds itself are not forced from it: the money for them would go to the company,
		 * and so to the buyer, which would get that part of it for nothing. */
		const uint32_t missing = issued - held - (own ? 0 : target->shares.Get(target->index));
		if (missing != 0 && tender.price > Money{INT64_MAX / 8 / missing}) return plan;
		const Money total = tender.price * missing;
		/* Paying more than the shares are worth moves money to the sellers, of which the market is one anyway. */
		Money payment = 0;
		if (!own) {
			const Money value = GetShareHoldingValue(target, missing);
			/* With the parts of the market as they are once the offering company holds all of these shares. */
			const std::vector<ShareHolding> holdings = target->shares.Holdings();
			ShareRegister &reg = Company::Get(tender.target)->shares;
			const ShareRegister saved = reg;
			for (const ShareHolding &h : holdings) {
				if (h.holder != tender.offerer && h.holder != tender.target) reg.Move(h.holder, tender.offerer, h.shares);
			}
			const uint32_t claim = GetShareMarketClaim(tender.offerer);
			bool payable = true;
			for (const ShareHolding &h : holdings) {
				if (h.holder == tender.offerer || h.holder == tender.target || h.holder == SHARE_HOLDER_MARKET) continue;
				const Money excess = MulDivShares(static_cast<int64_t>(std::max<Money>(total - value, 0)), h.shares, missing, false);
				const std::optional<Money> part = GetShareMarketPayment(excess, claim, GetShareMarketClaim(h.holder));
				payable = payable && part.has_value();
				if (part.has_value()) payment += *part;
			}
			reg = saved;
			if (!payable) return plan;
		}
		if (total + payment <= funds) {
			plan.squeeze_out = true;
			plan.cost = total;
			plan.market_payment = payment;
		}
	}
	return plan;
}

/** Give money for shares to their former holder. */
static void PayShareHolder(CompanyID holder, Money amount)
{
	if (holder == SHARE_HOLDER_MARKET) {
		_share_state.market_cash += amount;
	} else {
		SubtractMoneyFromCompany(holder, CommandCost(ExpensesType::Other, -amount));
	}
}

/**
 * Carry out planned purchases of a tender offer. The sellers are paid, taking the money from the offering company is
 * left to the caller. A squeeze-out ends all tender offers for the company, including \a tender.
 * @param tender The tender offer, a copy as the list of tenders may be changed.
 * @param plan Result of #PlanTenderSettlement.
 */
void ApplyTenderSettlement(const ShareTender tender, const TenderSettlement &plan)
{
	Company *target = Company::Get(tender.target);

	/* What the market sells moves the price. */
	const uint32_t of_market = plan.squeeze_out ? target->shares.Get(SHARE_HOLDER_MARKET) : plan.market_shares;

	if (plan.squeeze_out) {
		const std::vector<ShareHolding> holdings = target->shares.Holdings();
		for (const ShareHolding &h : holdings) {
			if (h.holder == tender.offerer || h.holder == tender.target) continue;
			TransferShares(target, h.holder, tender.offerer, h.shares);
			PayShareHolder(h.holder, tender.price * h.shares);
		}
		target->shares_public = false;
		std::erase_if(_share_state.tenders, [&](const ShareTender &t) { return t.target == tender.target; });
	} else if (plan.market_shares > 0) {
		TransferShares(target, SHARE_HOLDER_MARKET, tender.offerer, plan.market_shares);
		PayShareHolder(SHARE_HOLDER_MARKET, tender.price * plan.market_shares);
	}
	if (of_market != 0) RecordShareMarketTrade(tender.target, of_market);
	_share_state.market_cash += plan.market_payment;
}

/** Monthly funds and mood of the market, paid dividend rates and progress of the tender offers. */
void SharesMonthlyLoop()
{
	if (!_settings_game.economy.allow_shares) return;
	const SharePropertyScope property;
	PruneAssetReceipts();

	/* Here rather than on loading, so that all players of a network game do it at the same time. */
	SeedShareMarket();
	_share_state.market_cash += ShareMarketInflow(GetWorldPopulation(), _economy.inflation_prices);

	for (Company *c : Company::Iterate()) {
		c->share_intake = 0;
		c->share_intake_issued = 0;
		/* What was traded moves the price less and less. */
		c->share_momentum /= 2;
	}

	/* The random numbers are taken one by one, as the order of the evaluation of arguments differs between compilers. */
	_share_state.wave = StepShareWalk(_share_state.wave, SHARE_WAVE_STEP, SHARE_WAVE_LOW, SHARE_WAVE_HIGH, Random());
	for (Company *c : Company::Iterate()) {
		if (_settings_game.economy.share_speculation) {
			const uint32_t walk = Random();
			const uint32_t event = Random();
			StepShareMood(c->share_mood, c->share_bubble, walk, event);
		}
		const bool rising = c->dividend_paid < c->dividend_rate * SHARE_DIVIDEND_UNITS;
		c->dividend_paid = StepShareDividend(c->dividend_paid, c->dividend_rate, rising ? Random() : 0);
	}

	/* A squeeze-out changes the list, so go through it by identifier. */
	std::vector<ShareOfferID> ids;
	for (const ShareTender &tender : _share_state.tenders) ids.push_back(tender.id);

	for (ShareOfferID id : ids) {
		auto it = std::ranges::find(_share_state.tenders, id, &ShareTender::id);
		if (it == _share_state.tenders.end()) continue;

		const ShareTender tender = *it;
		const TenderSettlement plan = PlanTenderSettlement(tender, GetShareFunds(tender.offerer));
		ApplyTenderSettlement(tender, plan);
		if (plan.cost + plan.market_payment != 0) SubtractMoneyFromCompany(tender.offerer, CommandCost(ExpensesType::Other, plan.cost + plan.market_payment));

		it = std::ranges::find(_share_state.tenders, id, &ShareTender::id);
		if (it != _share_state.tenders.end() && --it->months_left == 0) _share_state.tenders.erase(it);
	}
	InvalidateShareWindows();
}

/**
 * Pay the dividends of the quarter which has just ended. Like running costs they are paid even when the company does
 * not have the money.
 */
void PayShareDividends()
{
	if (!_settings_game.economy.allow_shares) return;

	for (Company *c : Company::Iterate()) {
		if (c->dividend_paid == 0 || c->num_valid_stat_ent == 0) continue;

		const int64_t profit = ClampAmount(c->old_economy[0].income + c->old_economy[0].expenses);
		const uint32_t issued = c->shares.Issued();
		if (profit <= 0 || issued == c->shares.Get(c->index)) continue;

		/* The rate applies to the whole profit, of which the other holders get their part. */
		const int64_t pool = MulDivShares(profit, c->dividend_paid, 100 * SHARE_DIVIDEND_UNITS, false);

		Money paid = 0;
		for (const ShareHolding &h : c->shares.Holdings()) {
			if (h.holder == c->index) continue;
			const Money amount = MulDivShares(pool, h.shares, issued, false);
			PayShareHolder(h.holder, amount);
			paid += amount;
		}
		SubtractMoneyFromCompany(c, CommandCost(ExpensesType::Other, paid));
	}
}
