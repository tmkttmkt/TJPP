/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file share_func.h Functions related to the share ledger. */

#ifndef SHARE_FUNC_H
#define SHARE_FUNC_H

#include "command_type.h"
#include "money_type.h"
#include "share_type.h"
#include <array>
#include <optional>

struct Company;
struct ShareOffer;
struct ShareTender;
struct ShareMoneyRequest;
struct TenderSettlement;

/** What the market gets from a sale of shares between two companies. */
struct ShareTradePayments {
	Money buyer = 0;  ///< Paid by the buyer on top of the price.
	Money seller = 0; ///< Paid by the seller out of the price and its money.
};

void InitializeShares();
Company *FoundShareSubsidiary(CompanyID owner, Money capital);
Money GetShareAssetValue(Money yearly_profit, Money balance);

CompanyID GetParentCompany(CompanyID company);
bool CanReceiveShares(CompanyID holder, CompanyID from, CompanyID target, uint32_t shares);
bool CanSqueezeOutShares(CompanyID holder, CompanyID target);
bool IsShareStructureOpen();
ShareOfferID GetNextShareID();
uint32_t GetShareRemovalCount();
void TransferShares(Company *target, CompanyID from, CompanyID to, uint32_t shares);
void IssueShares(Company *target, uint32_t shares, CompanyID holder = SHARE_HOLDER_MARKET);
void RemoveCompanyFromShares(CompanyID old_owner, CompanyID new_owner);
void NoteAssetReceipt(CompanyID giver, CompanyID receiver, Money amount);
void PursueBankruptDebt(const Company *c, Money paid);
void PruneAssetReceipts();
Money GetShareFunds(CompanyID company);
Money GetShareUnpaidDividends(const Company *c);
bool ShareOfferNeedsApproval(const ShareOffer &offer);
bool HasOtherCompanyShareholders(const Company *target, CompanyID except);

void ConvertLegacyShares();
void AfterLoadShares();
void MigrateShareMarket();
void SeedShareMarket();

bool IsInShareGroup(CompanyID home, CompanyID company);
bool HasFullShareControl(CompanyID home, CompanyID company);
bool IsRestrictedShareGuest(CompanyID home, CompanyID company);
bool IsShareGuestForbiddenCommand(Commands cmd);
bool IsShareParentPlayer(CompanyID home, CompanyID company);
bool IsShareCommandRefused(Commands cmd, CompanyID home, CompanyID company);
uint32_t GetShareMoneyVotes(const ShareMoneyRequest &request);
bool IsShareMoneyVotePassed(const ShareMoneyRequest &request);
StringID GetShareCommandRefusal(Commands cmd);
bool CanPayOutShareFunds(CompanyID company);
void ForgetShareHome(CompanyID company);
void NoteShareHome(CompanyID company);
CompanyID GetShareHome();
std::array<CompanyID, MAX_COMPANY_SHARE_OWNERS> GetLegacyShareOwners(const Company *c);

/**
 * Test whether a number of shares is two thirds of the issued ones, which takes a company private and decides about
 * its money.
 */
inline bool IsShareTwoThirds(uint64_t held, uint32_t issued)
{
	return held * 3 >= static_cast<uint64_t>(issued) * 2;
}

int64_t MulDivShares(int64_t value, int64_t factor, int64_t divisor, bool round_up);
Money CalculateShareValuation(Money profit, Money balance);
/**
 * The property of companies is added up from the whole map. While one of these exists that is done only once, so the
 * map and the vehicles must not change meanwhile.
 */
struct SharePropertyScope {
	SharePropertyScope();
	~SharePropertyScope();
	SharePropertyScope(const SharePropertyScope &) = delete;
	SharePropertyScope &operator=(const SharePropertyScope &) = delete;
};

/**
 * For drawing windows only: the property is added up at most every few seconds, as that takes long on large maps.
 * Never use this for the game itself, as each computer adds it up at another time.
 */
struct SharePropertyDisplayScope : SharePropertyScope {
	SharePropertyDisplayScope();
};

void ResetSharePropertyDisplay();
bool IsSharePropertyCommand(Commands cmd);

Money GetShareBalance(const Company *c, uint32_t paid);
Money GetShareExpectedProfit(const Company *c);
Money GetShareBaseValuation(const Company *c);
Money GetShareValuation(const Company *c);
Money GetShareValuation(const Company *c, uint32_t paid);
int64_t GetShareMomentum(const Company *c);
void RecordShareMarketTrade(CompanyID company, int64_t shares);
Money GetShareHoldingValue(const Company *c, uint32_t shares);
uint32_t GetShareMarketClaim(CompanyID company);
std::optional<Money> GetShareMarketPayment(Money amount, uint32_t from, uint32_t to);
std::optional<Money> GetShareTransferPayment(CompanyID from, CompanyID to, Money amount);
std::optional<Money> GetShareBuybackPayment(const Company *target, Money amount, CompanyID seller, uint32_t shares);
std::optional<ShareTradePayments> GetShareTradePayments(const Company *target, CompanyID buyer, CompanyID seller, uint32_t shares, Money price);
Money GetSharePrivatisationValuation(const Company *c);
Money GetSharePrice(const Company *c, uint32_t count = 1);
Money ShareMarketBuyCost(Money valuation, uint32_t issued, int64_t momentum, uint32_t shares);
Money ShareMarketSellProceeds(Money valuation, uint32_t issued, int64_t momentum, uint32_t shares);
Money GetShareAccruedDividend(const Company *c, uint32_t shares, uint32_t paid);
Money GetShareBuyCost(const Company *c, uint32_t shares);
std::optional<Money> GetShareBuyTotal(const Company *c, CompanyID buyer, uint32_t shares);
Money GetShareSaleProceeds(const Company *c, CompanyID seller, uint32_t shares);
Money GetShareSaleProceeds(const Company *c, CompanyID seller, uint32_t shares, uint32_t paid);
Money ShareIssueProceeds(Money valuation, uint32_t issued, uint32_t shares, bool round_up = true);
Money GetShareIssueProceeds(const Company *c, uint32_t shares, CompanyID holder = SHARE_HOLDER_MARKET);
uint32_t ShareMarketSharesForPrice(Money valuation, uint32_t issued, int64_t momentum, uint32_t market_shares, Money price, uint32_t paid = 0);
Money ShareMinimumPrivatisationPrice(Money valuation, uint32_t issued, int64_t momentum, uint32_t market_shares, uint32_t paid = 0);
Money AddShareBuyPremium(Money price, uint32_t paid);
int64_t GetShareRatedMoodFactor(int32_t wave, int32_t mood, int32_t bubble, bool recession, uint32_t paid);
uint32_t GetShareIntakeLimit(uint32_t issued, uint32_t paid);
uint32_t GetShareIntakeRoom(const Company *c, uint32_t paid);
uint32_t GetShareIntakeRoom(const Company *c);
Money GetShareMinimumPrivatisationPrice(const Company *c, uint32_t market_shares);
Money ShareMarketInflow(uint64_t population, uint64_t inflation);

void RecordShareMonths();
void InitShareHistory(Company *c);
uint32_t StepShareDividend(uint32_t paid, uint8_t target, uint32_t random);
int32_t StepShareWalk(int32_t value, int32_t step, int32_t low, int32_t high, uint32_t random);
void StepShareMood(int32_t &mood, int32_t &bubble, uint32_t random_walk, uint32_t random_event);
uint32_t GetShareMoodFactor(int32_t wave, int32_t mood, int32_t bubble, bool recession);

TenderSettlement PlanTenderSettlement(const ShareTender &tender, Money funds);
void ApplyTenderSettlement(const ShareTender tender, const TenderSettlement &plan);

void SharesMonthlyLoop();
void PayShareDividends();

#endif /* SHARE_FUNC_H */
