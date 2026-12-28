/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file share_type.h Types related to company shares. */

#ifndef SHARE_TYPE_H
#define SHARE_TYPE_H

#include "company_type.h"
#include "money_type.h"
#include <algorithm>
#include <vector>

static constexpr uint32_t SHARES_INITIAL = 10000;                      ///< Shares of a company before it issues more.
static constexpr uint32_t SHARES_MAX_ISSUED = 1000000000;              ///< Technical limit of the issued shares, keeps the price arithmetic in range.
static constexpr uint32_t SHARES_PER_LEGACY_SLOT = SHARES_INITIAL / 4; ///< Shares of one 25% slot of the old share system.
static constexpr CompanyID SHARE_HOLDER_MARKET = OWNER_NONE;           ///< Holder value of the stock market.
static constexpr uint MAX_SHARE_OFFERS_PER_COMPANY = 32;               ///< Open offers a single company may have.
static constexpr uint8_t SHARE_TENDER_MONTHS = 3;                      ///< Months a tender offer stays open.
static constexpr int64_t SHARE_MIN_VALUATION = 10000;                  ///< Lowest valuation of a company.
static constexpr int64_t SHARE_MAX_VALUATION = 1000000000000000;       ///< Highest valuation of a company.
static constexpr int64_t SHARE_MAX_TENDER_PRICE = 1000000000000;       ///< Highest price per share of a tender offer.
static constexpr uint8_t SHARE_LISTING_DIVIDEND = 35;                  ///< Dividend percentage when a company goes public.
static constexpr uint32_t SHARE_DIVIDEND_UNITS = 10000;                ///< Units of the paid dividend rate per percent.
static constexpr uint32_t SHARE_DIVIDEND_RAISE = 4;                    ///< Most points the paid dividend rate rises by in a month.
static constexpr uint32_t SHARE_MIN_ISSUE_PROCEEDS = 100;              ///< Least money for new shares, so that rounding stays below 1%.
static constexpr uint SHARE_HISTORY_MONTHS = 24;                       ///< Months of figures a valuation is based on.
static constexpr uint32_t SHARE_CLAIM_UNITS = 1000000000;              ///< The whole of a company, for the part of the market in its money.

/** Figures of one month of a company, which its valuation is based on. */
struct ShareMonth {
	Money income = 0;   ///< Income of the month.
	Money expenses = 0; ///< Expenses of the month, not positive.
	Money base = 0;     ///< Earnings part of the valuation at the end of the month, without market mood.
};

/** Identifier of a share offer or tender offer. */
using ShareOfferID = uint32_t;

/** The number of shares a single holder has. */
struct ShareHolding {
	CompanyID holder; ///< Company or #SHARE_HOLDER_MARKET.
	uint32_t shares;  ///< Number of shares, never zero.

	bool operator==(const ShareHolding &) const = default;
};

/** Who holds the shares of one company. The number of issued shares is the sum of the holdings. */
class ShareRegister {
	std::vector<ShareHolding> holdings; ///< Sorted by holder, without empty entries.

public:
	/** Give the initial shares to a single holder. */
	void Reset(CompanyID issuer)
	{
		this->holdings.assign(1, ShareHolding{issuer, SHARES_INITIAL});
	}

	/**
	 * Get the number of shares of a holder.
	 * @param holder The holder to look for.
	 * @return The number of shares, possibly zero.
	 */
	uint32_t Get(CompanyID holder) const
	{
		for (const ShareHolding &h : this->holdings) {
			if (h.holder == holder) return h.shares;
		}
		return 0;
	}

	/**
	 * Move shares from one holder to another.
	 * @param from Current holder.
	 * @param to New holder.
	 * @param shares Number of shares to move.
	 * @return False, without changing anything, when \a from does not have enough shares.
	 */
	bool Move(CompanyID from, CompanyID to, uint32_t shares)
	{
		if (this->Get(from) < shares) return false;
		if (from == to || shares == 0) return true;
		this->Add(from, -static_cast<int64_t>(shares));
		this->Add(to, shares);
		return true;
	}

	/**
	 * Issue new shares to a holder.
	 * @param holder Receiver of the shares.
	 * @param shares Number of new shares.
	 * @return False, without changing anything, when this would exceed #SHARES_MAX_ISSUED.
	 */
	bool Issue(CompanyID holder, uint32_t shares)
	{
		if (this->Total() + shares > SHARES_MAX_ISSUED) return false;
		if (shares != 0) this->Add(holder, shares);
		return true;
	}

	/** Get the sum of all holdings, wide enough for broken savegame data. */
	uint64_t Total() const
	{
		uint64_t total = 0;
		for (const ShareHolding &h : this->holdings) total += h.shares;
		return total;
	}

	/** Get the number of issued shares. */
	uint32_t Issued() const { return static_cast<uint32_t>(this->Total()); }

	/** All holders with at least one share, sorted by holder. */
	const std::vector<ShareHolding> &Holdings() const { return this->holdings; }

	/** Replace the holdings with unchecked data from a savegame. */
	void Assign(std::vector<ShareHolding> data) { this->holdings = std::move(data); }

private:
	void Add(CompanyID holder, int64_t delta)
	{
		auto it = std::ranges::lower_bound(this->holdings, holder.base(), {}, [](const ShareHolding &h) { return h.holder.base(); });
		if (it == this->holdings.end() || it->holder != holder) it = this->holdings.insert(it, ShareHolding{holder, 0});
		it->shares = static_cast<uint32_t>(it->shares + delta);
		if (it->shares == 0) this->holdings.erase(it);
	}
};

#endif /* SHARE_TYPE_H */
