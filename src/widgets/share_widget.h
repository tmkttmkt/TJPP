/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file share_widget.h Types related to the share widgets. */

#ifndef WIDGETS_SHARE_WIDGET_H
#define WIDGETS_SHARE_WIDGET_H

/** Widgets of the #CompanySharesWindow class. */
enum CompanySharesWidgets : WidgetID {
	WID_CS_CAPTION,        ///< Caption of the window.
	WID_CS_INFO,           ///< State, prices and dividend of the company.
	WID_CS_HOLDERS_HEADER, ///< Heading of the list of holders.
	WID_CS_HOLDERS,        ///< List of holders.
	WID_CS_SCROLLBAR,      ///< Scrollbar of the list of holders.
	WID_CS_BUY,            ///< Buy from the stock market.
	WID_CS_SELL,           ///< Sell to the stock market, or go public.
	WID_CS_TENDER,         ///< Make a tender offer.
	WID_CS_TENDER_PRIVATE, ///< Make a tender offer which takes the company private.
	WID_CS_OFFER,          ///< Offer shares to another company.
	WID_CS_DIVIDEND,       ///< Change the dividend rate.
	WID_CS_MARKET,         ///< Open the stock market window.
	WID_CS_OFFERS,         ///< Open the list of offers.
	WID_CS_ISSUE,          ///< Issue new shares.
	WID_CS_ISSUE_APPROVE,  ///< Allow a subsidiary to issue new shares.
	WID_CS_ISSUE_SELF,     ///< Issue new shares to the company itself.
	WID_CS_ISSUE_PARENT,   ///< Buy new shares of a subsidiary.
};

/** Widgets of the #ShareMarketWindow class. */
enum ShareMarketWidgets : WidgetID {
	WID_SM_INFO,      ///< Money of the market.
	WID_SM_HEADER,    ///< Headings of the columns.
	WID_SM_LIST,      ///< List of companies.
	WID_SM_SCROLLBAR, ///< Scrollbar of the list of companies.
	WID_SM_OFFERS,    ///< Open the list of offers.
};

/** Widgets of the #ShareOffersWindow class. */
enum ShareOffersWidgets : WidgetID {
	WID_SO_LIST,          ///< Offers and tender offers.
	WID_SO_SCROLLBAR,     ///< Scrollbar of the list.
	WID_SO_DETAIL,        ///< Why the selected entry cannot be taken up.
	WID_SO_ACCEPT,        ///< Accept a bilateral offer.
	WID_SO_REJECT,        ///< Reject a bilateral offer.
	WID_SO_APPROVE,       ///< Approve a bilateral offer as issuing company.
	WID_SO_TENDER_ACCEPT, ///< Sell shares to a tender offer.
	WID_SO_WITHDRAW,      ///< Withdraw an own offer or tender offer.
};

#endif /* WIDGETS_SHARE_WIDGET_H */
