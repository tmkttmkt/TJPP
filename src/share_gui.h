/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file share_gui.h Windows for trading company shares. */

#ifndef SHARE_GUI_H
#define SHARE_GUI_H

#include "company_type.h"

struct ShareOffer;
struct ShareTender;
struct ShareMoneyRequest;

void ShowCompanyShares(CompanyID company);
void ShowShareMarket();
void ShowShareOffers();
void PostShareMoneyRequest(CompanyID dest, Money amount);
void AddShareOfferNews(const ShareOffer &offer);
void AddShareTenderNews(const ShareTender &tender);
void AddShareIssueApprovalNews(CompanyID target, uint32_t shares);
void AddShareMoneyRequestNews(const ShareMoneyRequest &request);
void AddShareMoneySentNews(const ShareMoneyRequest &request);
void AddDebtPursuedNews(const Company *bankrupt, CompanyID receiver, Money amount);
void InvalidateShareWindows();
void CloseShareWindows();

#endif /* SHARE_GUI_H */
