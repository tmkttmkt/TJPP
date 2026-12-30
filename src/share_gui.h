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
#include "strings_type.h"
#include "window_type.h"
#include <map>
#include <string>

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

struct Window;
enum class TooltipCloseCondition : uint8_t;

/** Why buttons of a window are disabled, which is added to their tooltips. */
class ButtonReasons {
	std::map<WidgetID, std::string> reasons; ///< Reasons of the disabled buttons.

public:
	/**
	 * Enable a button, or disable it and remember why.
	 * @param w Window of the button.
	 * @param widget The button.
	 * @param tip Usual tooltip of the button.
	 * @param reason Why it cannot be used, STR_NULL when it can be.
	 */
	void Set(Window *w, WidgetID widget, StringID tip, StringID reason);

	/** As above, with a reason which is a text already, empty when the button can be used. */
	void Set(Window *w, WidgetID widget, StringID tip, const std::string &reason);

	/** For Window::OnTooltip: show the tooltip with the reason, if the button is disabled. */
	bool ShowTooltip(Window *w, WidgetID widget, TooltipCloseCondition close_cond) const;
};

#endif /* SHARE_GUI_H */
