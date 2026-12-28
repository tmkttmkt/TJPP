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
#include "command_type.h"
#include "company_base.h"
#include "company_func.h"
#include "economy_func.h"
#include "share_base.h"
#include "share_func.h"
#include "share_gui.h"
#include "town.h"
#include "vehicle_base.h"
#include "aircraft.h"
#include "window_func.h"
#include "core/random_func.hpp"

#include "safeguards.h"

/** Buy and sell prices are this many thousandths above and below the value of the shares. */
static constexpr int64_t SHARE_PRICE_SPREAD = 30;
/** Money the market receives each month per inhabitant of all towns, before inflation. */
static constexpr uint64_t SHARE_MARKET_INFLOW_PER_PERSON = 2;
/** Tenths of a year of expected profit a company is worth without paying any dividend. */
static constexpr int64_t SHARE_PROFIT_TENTHS = 25;
/**
 * Years of expected profit which a paid dividend rate of 100% adds to the value. A paid rate moves by 2% of the
 * difference to its target each month, so while it goes down to 0 a company still pays 1 / 0.02 = 50 months of the old
 * rate, 4.17 years of profit (4.0 years with payments at the rate of the end of each quarter). Raising the rate,
 * selling shares and lowering it again therefore costs more in dividends than the higher price brought. This only holds
 * while these years do not get the premium of the price curve, so this part of a price is the same for every share.
 * For the same reason it counts no profit which only growth promises, see #GetShareDividendProfit.
 */
static constexpr int64_t SHARE_DIVIDEND_YEARS = 4;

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
	if (round_up && remainder != 0) quotient++;
	return static_cast<int64_t>(std::min<uint64_t>(quotient, INT64_MAX));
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

/**
 * Profit years which the paid dividend rate adds to a valuation.
 * @param profit Expected profit of a year.
 * @param paid Paid dividend rate, in units of 1 / #SHARE_DIVIDEND_UNITS percent.
 * @return The value.
 */
static int64_t ShareDividendValue(Money profit, uint32_t paid)
{
	const int64_t years = std::max<int64_t>(ClampAmount(profit), 0) * SHARE_DIVIDEND_YEARS;
	return MulDivShares(years, std::min<uint32_t>(paid, 100 * SHARE_DIVIDEND_UNITS), 100 * SHARE_DIVIDEND_UNITS, false);
}

/**
 * Valuation following from the figures of a company, without the mood of the market.
 * @param profit Expected profit of a year.
 * @param dividend_profit Profit which the dividend rate counts with.
 * @param paid Paid dividend rate, in units of 1 / #SHARE_DIVIDEND_UNITS percent.
 * @param balance Money, vehicles and shares less debts, counted as they are.
 * @return The valuation, between #SHARE_MIN_VALUATION and #SHARE_MAX_VALUATION.
 */
Money CalculateShareValuation(Money profit, Money dividend_profit, uint32_t paid, Money balance)
{
	return ClampValuation(std::max<int64_t>(ClampAmount(profit), 0) * SHARE_PROFIT_TENTHS / 10 + ShareDividendValue(dividend_profit, paid) +
			std::max<int64_t>(ClampAmount(balance), 0));
}

/**
 * Profit a company can be expected to make in a year: the profit of the last twelve months, raised or lowered by the
 * growth of its income against the twelve months before. The current month counts with what has happened so far, and
 * the month a year ago with the part which is not yet replaced, so the figure has no step at the end of a month.
 * @param c The company.
 * @return The expected profit and the profit of the last twelve months as it was, both not negative.
 */
static std::pair<Money, Money> GetShareProfits(const Company *c)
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
	if (history.size() < SHARE_HISTORY_MONTHS || previous_income <= 0) return {expected, expected};
	const int64_t growth = Clamp<int64_t>(MulDivShares(std::max<int64_t>(ClampAmount(income), 0), 1000, previous_income, false), 0, 2000);
	return {MulDivShares(expected, growth, 1000, false), expected};
}

/** Profit a company can be expected to make in a year, see #GetShareProfits. */
Money GetShareExpectedProfit(const Company *c)
{
	return GetShareProfits(c).first;
}

/**
 * Profit which the dividend rate counts with: the expected one, but not more than the last twelve months brought.
 * Dividends are paid out of profit which is really made, so growth which does not last would otherwise add more to the
 * price than the higher rate ever costs.
 * @param c The company.
 * @return The profit, not negative.
 */
Money GetShareDividendProfit(const Company *c)
{
	const auto [expected, made] = GetShareProfits(c);
	return std::min(expected, made);
}

/** Money for the dividends of the running quarter, as far as it has passed, if all shares got them. */
static int64_t GetShareDividendPool(const Company *c, uint32_t paid)
{
	const int64_t profit = ClampAmount(c->cur_economy.income + c->cur_economy.expenses);
	if (profit <= 0) return 0;
	return MulDivShares(profit, paid, 100 * SHARE_DIVIDEND_UNITS, false);
}

/** Part of a dividend pool which other holders than the company itself get, when they hold \a others of \a issued shares. */
static int64_t GetShareDividendOwed(int64_t pool, uint32_t others, uint32_t issued)
{
	return MulDivShares(pool, others, issued, false);
}

/**
 * Money and vehicles of a company less its loan and the dividends it owes by now, without the shares it holds. They are
 * counted with what they turn into at once: a vehicle sells for its value. Stations and other infrastructure cannot be
 * sold, so building them does not raise the price of a share.
 * @param c The company.
 * @param paid Paid dividend rate which the owed dividends follow from.
 * @return The value, not negative.
 */
Money GetShareBalance(const Company *c, uint32_t paid)
{
	Money vehicles = 0;
	for (const Vehicle *v : Vehicle::Iterate()) {
		if (v->owner != c->index || HasBit(v->subtype, GVSF_VIRTUAL)) continue;
		if (v->type == VehicleType::Train || v->type == VehicleType::Road || v->type == VehicleType::Ship ||
				(v->type == VehicleType::Aircraft && Aircraft::From(v)->IsNormalAircraft())) {
			vehicles += v->value;
		}
	}

	const uint32_t issued = c->shares.Issued();
	const Money owed = GetShareDividendOwed(GetShareDividendPool(c, paid), issued - c->shares.Get(c->index), issued);
	return std::max<Money>(c->money - c->current_loan - owed + vehicles, 0);
}

/** Earnings part of the valuation following from the current figures, without the mood of the market. */
Money GetShareBaseValuation(const Company *c)
{
	const auto [expected, made] = GetShareProfits(c);
	return MulDivShares(static_cast<int64_t>(std::max<Money>(expected, 0)), SHARE_PROFIT_TENTHS, 10, false) +
			ShareDividendValue(std::min(expected, made), c->dividend_paid);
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

/** Change an amount by the mood of the market about a company. */
static int64_t ScaleByShareMood(int64_t value, const Company *c)
{
	const bool speculation = _settings_game.economy.share_speculation;
	const uint32_t factor = GetShareMoodFactor(_share_state.wave, speculation ? c->share_mood : 0, speculation ? c->share_bubble : 0, EconomyIsInRecession());
	return MulDivShares(value, factor, 1000, false);
}

/** The parts of the value of a company. Only the first one follows the price curve. */
struct ShareValueParts {
	const Company *c = nullptr; ///< The company.
	int64_t earnings = 0;       ///< Years of expected profit, with the mood of the market.
	int64_t dividend = 0;       ///< What the dividend rate adds, with the mood of the market.
	int64_t balance = 0;        ///< Money and vehicles less debts.
	int64_t holdings = 0;       ///< Shares of other companies.

	int64_t Flat() const { return std::min<int64_t>(this->dividend + this->balance + this->holdings, SHARE_MAX_VALUATION); }
};

/**
 * What \a shares of a company are worth to a company holding them: their part of everything, with the average of the
 * price curve over all shares which companies hold. Shares are therefore worth the same whoever holds them, and however
 * they are divided among companies.
 */
static int64_t ShareHoldingValue(const ShareValueParts &target, uint32_t shares)
{
	const uint32_t issued = target.c->shares.Issued();
	const uint32_t market_shares = target.c->shares.Get(SHARE_HOLDER_MARKET);
	const int64_t earnings = MulDivShares(target.earnings, int64_t{4} * issued - market_shares, int64_t{4} * issued, false);
	const int64_t whole = std::min<int64_t>(earnings + target.Flat() + GetShareDividendPool(target.c, target.c->dividend_paid), SHARE_MAX_VALUATION);
	return MulDivShares(whole, shares, issued, false);
}

/**
 * Get the parts of the value of a company, with the shares it holds. Companies may hold shares of each other, so the
 * values of all companies below it are worked out together, until they do not change any more.
 * @param c The company.
 * @param paid Paid dividend rate of this company to count with.
 * @return The parts.
 */
static ShareValueParts GetShareValueParts(const Company *c, uint32_t paid)
{
	std::vector<ShareValueParts> parts;
	auto add = [&parts](const Company *company, uint32_t rate) {
		ShareValueParts p;
		p.c = company;
		p.earnings = ScaleByShareMood(MulDivShares(std::max<int64_t>(ClampAmount(GetShareExpectedProfit(company)), 0), SHARE_PROFIT_TENTHS, 10, false), company);
		p.dividend = ScaleByShareMood(ShareDividendValue(GetShareDividendProfit(company), rate), company);
		p.balance = ClampAmount(GetShareBalance(company, rate));
		parts.push_back(p);
	};

	add(c, paid);
	for (size_t i = 0; i < parts.size(); i++) {
		const CompanyID holder = parts[i].c->index;
		for (const Company *co : Company::Iterate()) {
			if (co->index == holder || co->shares.Get(holder) == 0) continue;
			if (std::ranges::none_of(parts, [co](const ShareValueParts &p) { return p.c == co; })) add(co, co->dividend_paid);
		}
	}

	/* Every round trip through a circle of holdings is at most half, so this settles quickly. */
	for (uint round = 0; round < 64; round++) {
		bool changed = false;
		for (ShareValueParts &holder : parts) {
			int64_t holdings = 0;
			for (const ShareValueParts &target : parts) {
				if (target.c == holder.c) continue;
				const uint32_t shares = target.c->shares.Get(holder.c->index);
				if (shares != 0) holdings = std::min<int64_t>(holdings + ShareHoldingValue(target, shares), SHARE_MAX_VALUATION);
			}
			if (holdings != holder.holdings) changed = true;
			holder.holdings = holdings;
		}
		if (!changed) break;
	}
	return parts.front();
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
	const ShareValueParts parts = GetShareValueParts(c, paid);
	return ClampValuation(parts.earnings + parts.Flat());
}

/** Valuation of a company at its paid dividend rate. */
Money GetShareValuation(const Company *c)
{
	return GetShareValuation(c, c->dividend_paid);
}

/**
 * Part of the valuation which does not take part in the price curve: everything but the years of expected profit.
 * @param c The company.
 * @param paid Paid dividend rate to count with.
 * @return The part, at most the valuation.
 */
Money GetShareFlatPart(const Company *c, uint32_t paid)
{
	const ShareValueParts parts = GetShareValueParts(c, paid);
	return std::min<Money>(parts.Flat(), ClampValuation(parts.earnings + parts.Flat()));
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
	const ShareValueParts parts = GetShareValueParts(c, c->dividend_paid);
	int64_t earnings = std::max<int64_t>(parts.earnings + parts.dividend, ClampAmount(GetShareBaseValuation(c)));
	for (const ShareMonth &month : c->share_history) earnings = std::max(earnings, ClampAmount(month.base));
	return ClampValuation(earnings + parts.balance + parts.holdings);
}

/**
 * Value of shares at the market price per share and the current number of shares on the market, without the difference
 * between buying and selling. Only for display, trades are priced by the whole block of shares.
 * @param c The company.
 * @param count Number of shares to give the price of, at most #SHARES_MAX_ISSUED.
 * @return The price.
 */
Money GetSharePrice(const Company *c, uint32_t count)
{
	const int64_t issued = c->shares.Issued();
	const int64_t part = 5 * issued - 2 * static_cast<int64_t>(c->shares.Get(SHARE_HOLDER_MARKET));
	const Money flat = GetShareFlatPart(c, c->dividend_paid);
	return MulDivShares(static_cast<int64_t>(GetShareValuation(c) - flat), count * part, 4 * issued * issued, false) +
			MulDivShares(static_cast<int64_t>(flat), count, issued, false);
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

	std::vector<std::pair<const Company *, uint32_t>> claims{{Company::Get(company), 0}};
	auto find = [&claims](CompanyID id) { return std::ranges::find_if(claims, [id](const auto &p) { return p.first->index == id; }); };
	for (size_t i = 0; i < claims.size(); i++) {
		for (const ShareHolding &h : claims[i].first->shares.Holdings()) {
			if (h.holder == SHARE_HOLDER_MARKET || !Company::IsValidID(h.holder) || find(h.holder) != claims.end()) continue;
			claims.emplace_back(Company::Get(h.holder), 0);
		}
	}

	for (uint round = 0; round < 64; round++) {
		bool changed = false;
		for (auto &[c, claim] : claims) {
			const uint32_t issued = c->shares.Issued();
			uint64_t sum = 0;
			for (const ShareHolding &h : c->shares.Holdings()) {
				if (h.holder == c->index) continue;
				uint32_t of_holder = 0;
				if (h.holder == SHARE_HOLDER_MARKET) {
					of_holder = SHARE_CLAIM_UNITS;
				} else if (auto it = find(h.holder); it != claims.end()) {
					of_holder = it->second;
				}
				sum += MulDivShares(of_holder, h.shares, issued, false);
			}
			const uint32_t result = static_cast<uint32_t>(std::min<uint64_t>(sum, SHARE_CLAIM_UNITS));
			if (result != claim) changed = true;
			claim = result;
		}
		if (!changed) break;
	}
	return claims.front().second;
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
	const uint32_t claim = GetShareMarketClaim(target->index);
	const uint32_t of_seller = seller == SHARE_HOLDER_MARKET ? SHARE_CLAIM_UNITS : GetShareMarketClaim(seller);
	const uint32_t leaving = static_cast<uint32_t>(MulDivShares(of_seller, shares, target->shares.Issued(), false));
	return GetShareMarketPayment(amount, claim - std::min(claim, leaving), 0);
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
	ShareTradePayments payments;
	Money value = GetShareHoldingValue(target, shares);
	/* The price of own shares becomes money of the company whose shares the buyer then holds. */
	if (target->index == seller) value += Money{MulDivShares(static_cast<int64_t>(price), shares, target->shares.Issued(), false)};

	auto [buyer_claim, seller_claim] = GetShareMarketClaimsAfter(target, buyer, seller, shares);
	/* How the claim of the issuer rises with shares it sells is already part of \a value. */
	if (target->index == seller) seller_claim = GetShareMarketClaim(seller);
	std::optional<Money> of_buyer = target->index == buyer ?
			GetShareBuybackPayment(target, price, seller, shares) :
			GetShareMarketPayment(price - value, buyer_claim, seller_claim);
	/* Selling own shares costs the company nothing which the market would have a part of. */
	std::optional<Money> of_seller = target->index == seller ?
			std::optional<Money>{Money{0}} :
			/* Shares given back to their issuer become its own ones, of which the market has no part. */
			GetShareMarketPayment(value - price, seller_claim, target->index == buyer ? 0 : buyer_claim);
	if (!of_buyer.has_value() || !of_seller.has_value()) return std::nullopt;
	payments.buyer = *of_buyer;
	payments.seller = *of_seller;
	return payments;
}

/**
 * Money a company gets for new shares: what each share is worth now, so that neither the old holders nor the market
 * lose anything.
 * @param c The company.
 * @param shares Number of new shares.
 * @return The money.
 */
Money GetShareIssueProceeds(const Company *c, uint32_t shares)
{
	const uint32_t issued = c->shares.Issued();
	const uint32_t others = issued - c->shares.Get(c->index);
	const int64_t pool = GetShareDividendPool(c, c->dividend_paid);
	/* The new shares get dividends for the running quarter as well, so the company owes more afterwards. */
	const int64_t owed_more = GetShareDividendOwed(pool, others + shares, issued + shares) - GetShareDividendOwed(pool, others, issued);
	return ShareIssueProceeds(GetShareValuation(c), issued, shares) + GetShareAccruedDividend(c, shares, c->dividend_paid) + Money{std::max<int64_t>(owed_more, 0)};
}

/**
 * Value of the shares between two numbers of shares on the market. The flat part of the valuation is spread evenly over
 * the shares, the rest follows the price curve.
 */
static int64_t ShareRangeValue(Money valuation, Money flat, uint32_t issued, uint32_t from, uint32_t to, bool round_up)
{
	assert(from <= to && to <= issued && issued <= SHARES_MAX_ISSUED);
	assert(flat >= 0 && flat <= valuation);
	const int64_t weight = static_cast<int64_t>(to - from) * (int64_t{5} * issued - from - to);
	return MulDivShares(static_cast<int64_t>(valuation - flat), weight, int64_t{4} * issued * issued, round_up) +
			MulDivShares(static_cast<int64_t>(flat), to - from, issued, round_up);
}

/**
 * Price of buying shares from the market.
 * @param valuation Valuation of the company.
 * @param flat Part of the valuation which does not follow the price curve.
 * @param issued Issued shares of the company.
 * @param market_shares Shares of the company the market holds.
 * @param shares Shares to buy, at most \a market_shares.
 * @return The price of all shares together.
 */
Money ShareMarketBuyCost(Money valuation, Money flat, uint32_t issued, uint32_t market_shares, uint32_t shares)
{
	const int64_t value = ShareRangeValue(valuation, flat, issued, market_shares - shares, market_shares, true);
	return MulDivShares(value, 1000 + SHARE_PRICE_SPREAD, 1000, true);
}

/**
 * Money received for selling shares to the market.
 * @param valuation Valuation of the company.
 * @param flat Part of the valuation which does not follow the price curve.
 * @param issued Issued shares of the company.
 * @param market_shares Shares of the company the market holds before the sale.
 * @param shares Shares to sell, at most \a issued - \a market_shares.
 * @return The money for all shares together.
 */
Money ShareMarketSellProceeds(Money valuation, Money flat, uint32_t issued, uint32_t market_shares, uint32_t shares)
{
	const int64_t value = ShareRangeValue(valuation, flat, issued, market_shares, market_shares + shares, false);
	return MulDivShares(value, 1000 - SHARE_PRICE_SPREAD, 1000, false);
}

/**
 * Value of new shares: what a share is worth, without the price curve and without the difference between buying and
 * selling. The price curve must not apply here, as a company could issue shares at the top of the curve and buy them
 * back further down.
 * @param valuation Valuation of the company.
 * @param issued Issued shares before.
 * @param shares Number of new shares.
 * @return The value of all new shares together.
 */
Money ShareIssueProceeds(Money valuation, uint32_t issued, uint32_t shares)
{
	return MulDivShares(static_cast<int64_t>(valuation), shares, issued, true);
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
	return ShareMarketBuyCost(GetShareValuation(c), GetShareFlatPart(c, c->dividend_paid), c->shares.Issued(), c->shares.Get(SHARE_HOLDER_MARKET), shares) +
			GetShareAccruedDividend(c, shares, c->dividend_paid);
}

/**
 * Money a company has to pay for buying shares from the market: the price, and for its own shares also the part of the
 * market in the money which leaves it with that. Its own shares never cost less than new ones bring, see
 * #GetShareIssueProceeds: the price curve is below what a share is worth while the market holds more than half, so a
 * company could otherwise gain by issuing shares and buying them back, as often as it likes.
 * @param c Company whose shares are bought.
 * @param buyer Buying company.
 * @param shares Shares to buy, at most those the market holds.
 * @return The money, or nothing when the part of the market cannot be made up for.
 */
std::optional<Money> GetShareBuyTotal(const Company *c, CompanyID buyer, uint32_t shares)
{
	Money cost = GetShareBuyCost(c, shares);
	if (c->index != buyer) return cost;
	cost = std::max(cost, ShareIssueProceeds(GetShareValuation(c), c->shares.Issued(), shares) + GetShareAccruedDividend(c, shares, c->dividend_paid));
	const std::optional<Money> payment = GetShareBuybackPayment(c, cost, SHARE_HOLDER_MARKET, shares);
	if (!payment.has_value()) return std::nullopt;
	return cost + *payment;
}

/**
 * Money received for selling shares to the market.
 * @param c Company whose shares are sold.
 * @param shares Shares to sell, at most those the market does not hold.
 * @return The money.
 */
Money GetShareSaleProceeds(const Company *c, uint32_t shares)
{
	return ShareMarketSellProceeds(GetShareValuation(c), GetShareFlatPart(c, c->dividend_paid), c->shares.Issued(), c->shares.Get(SHARE_HOLDER_MARKET), shares) +
			GetShareAccruedDividend(c, shares, c->dividend_paid);
}

/** Smallest block used to compare a price per share with the market, so that rounding of whole money units does not matter. */
static uint32_t GetSharePriceBlock(uint32_t issued)
{
	return std::max<uint32_t>(issued / 100, 1);
}

/**
 * How many shares the market is willing to sell at a fixed price per share.
 * The market sells as long as a block of one hundredth of the shares starting at the current one is not worth more.
 * @param valuation Valuation of the company.
 * @param flat Part of the valuation which does not follow the price curve.
 * @param issued Issued shares of the company.
 * @param market_shares Shares of the company the market holds.
 * @param price Offered price per share.
 * @return Number of shares.
 */
uint32_t ShareMarketSharesForPrice(Money valuation, Money flat, uint32_t issued, uint32_t market_shares, Money price)
{
	const uint32_t block = GetSharePriceBlock(issued);
	/* The price of the next share only rises while the market sells, so search for the last acceptable one. */
	uint32_t low = 0;
	uint32_t high = market_shares;
	while (low < high) {
		const uint32_t middle = low + (high - low + 1) / 2;
		const uint32_t from = std::min<uint32_t>(market_shares - middle, issued - block);
		if (ShareMarketBuyCost(valuation, flat, issued, from + block, block) <= price * block) {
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
 * @param flat Part of the valuation which does not follow the price curve.
 * @param issued Issued shares of the company.
 * @param market_shares Shares of the company the market holds.
 * @return Price per share.
 */
Money ShareMinimumPrivatisationPrice(Money valuation, Money flat, uint32_t issued, uint32_t market_shares)
{
	const uint32_t shares = std::max(market_shares, GetSharePriceBlock(issued));
	const int64_t all = static_cast<int64_t>(ShareMarketBuyCost(valuation, flat, issued, shares, shares));
	return (all + shares - 1) / shares;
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
 * Move the paid dividend rate towards the target of the company by one month: by 2% of the difference.
 * @param paid Rate so far, in units of 1 / #SHARE_DIVIDEND_UNITS percent.
 * @param target Target percentage.
 * @return The new rate.
 */
uint32_t StepShareDividend(uint32_t paid, uint8_t target)
{
	const int64_t difference = static_cast<int64_t>(target) * SHARE_DIVIDEND_UNITS - paid;
	/* Round away from zero, so that the target is reached in the end. */
	const int64_t step = (difference * 2 + (difference > 0 ? 99 : -99)) / 100;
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
	if (_share_state.market_seeded || population == 0) return;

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
	const Money flat = GetShareFlatPart(target, target->dividend_paid);
	uint32_t shares = for_shares > 0 ? ShareMarketSharesForPrice(valuation, flat, issued, market_shares, for_shares) : 0;
	const int64_t affordable = std::max<int64_t>(static_cast<int64_t>(funds), 0) / static_cast<int64_t>(tender.price);
	shares = static_cast<uint32_t>(std::min<int64_t>(shares, affordable));
	/* A company pays for its own shares at least what they are worth, see #GetShareBuyTotal. */
	if (tender.offerer == tender.target && tender.price < Money{MulDivShares(static_cast<int64_t>(valuation + accrued), 1, issued, true)}) shares = 0;
	if (!CanReceiveShares(tender.offerer, tender.target, shares)) shares = issued / 2 > held ? issued / 2 - held : 0;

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
			tender.price >= ShareMinimumPrivatisationPrice(GetSharePrivatisationValuation(target), flat, issued, tender.market_float) &&
			CanReceiveShares(tender.offerer, tender.target, issued - held) &&
			/* Without giving money, the offering company cannot name a price which other companies then get. */
			(_settings_game.economy.give_money || !HasOtherCompanyShareholders(target, tender.offerer))) {
		/* The shares a company holds itself are not forced from it: the money for them would go to the company,
		 * and so to the buyer, which would get that part of it for nothing. */
		const uint32_t missing = issued - held - (own ? 0 : target->shares.Get(target->index));
		const Money total = tender.price * missing;
		/* Paying more than the shares are worth moves money to the sellers, of which the market is one anyway. */
		Money payment = 0;
		if (!own) {
			const Money value = GetShareHoldingValue(target, missing);
			const uint32_t claim = GetShareMarketClaim(tender.offerer);
			for (const ShareHolding &h : target->shares.Holdings()) {
				if (h.holder == tender.offerer || h.holder == tender.target || h.holder == SHARE_HOLDER_MARKET) continue;
				const Money excess = MulDivShares(static_cast<int64_t>(std::max<Money>(total - value, 0)), h.shares, missing, false);
				const std::optional<Money> part = GetShareMarketPayment(excess, claim, GetShareMarketClaim(h.holder));
				if (!part.has_value()) return plan;
				payment += *part;
			}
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
	_share_state.market_cash += plan.market_payment;
}

/** Monthly funds and mood of the market, paid dividend rates and progress of the tender offers. */
void SharesMonthlyLoop()
{
	if (!_settings_game.economy.allow_shares) return;

	_share_state.market_cash += ShareMarketInflow(GetWorldPopulation(), _economy.inflation_prices);

	/* The random numbers are taken one by one, as the order of the evaluation of arguments differs between compilers. */
	_share_state.wave = StepShareWalk(_share_state.wave, SHARE_WAVE_STEP, SHARE_WAVE_LOW, SHARE_WAVE_HIGH, Random());
	for (Company *c : Company::Iterate()) {
		if (_settings_game.economy.share_speculation) {
			const uint32_t walk = Random();
			const uint32_t event = Random();
			StepShareMood(c->share_mood, c->share_bubble, walk, event);
		}
		c->dividend_paid = StepShareDividend(c->dividend_paid, c->dividend_rate);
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
