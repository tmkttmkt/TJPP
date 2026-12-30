/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file asset_transfer_widget.h Types related to the asset transfer widgets. */

#ifndef WIDGETS_ASSET_TRANSFER_WIDGET_H
#define WIDGETS_ASSET_TRANSFER_WIDGET_H

#include "../asset_transfer_type.h"

/** Widgets of the #AssetTransferWindow class, grouped by department. */
enum AssetTransferWidgets : WidgetID {
	WID_AT_CAPTION,                        ///< Caption of the window.
	WID_AT_TAB_FOUND,                      ///< Found a subsidiary and list the group.
	WID_AT_TAB_SPINOFF,                    ///< Move assets to a new subsidiary.
	WID_AT_TAB_TRANSFER,                   ///< Transfer to an existing company.
	WID_AT_TAB_OFFERS,                     ///< Incoming and outgoing offers.
	WID_AT_BODY,                           ///< Subsidiaries or asset operations.
	WID_AT_FUNDS,                          ///< Capital available to invest.
	WID_AT_FOUND,                          ///< Enter capital and found a subsidiary.
	WID_AT_CHILDREN,                       ///< Companies below this company.
	WID_AT_CHILD_SCROLLBAR,                ///< Scrollbar for subsidiaries.
	WID_AT_INPUT,                          ///< Selection editor or received/sent offers.
	WID_AT_ACTIONS,                        ///< Execute or answer an offer.
	WID_AT_LABEL,                          ///< Names of the departments.
	WID_AT_LAND = WID_AT_LABEL + ASSET_LAND_DEPARTMENTS,        ///< How much land moves.
	WID_AT_ADD = WID_AT_LAND + ASSET_LAND_DEPARTMENTS,          ///< Add an area.
	WID_AT_SUBTRACT = WID_AT_ADD + ASSET_LAND_DEPARTMENTS,      ///< Take an area out.
	WID_AT_VEHICLES = WID_AT_SUBTRACT + ASSET_LAND_DEPARTMENTS, ///< Which vehicles move.
	WID_AT_GROUPS = WID_AT_VEHICLES + ASSET_VEHICLE_DEPARTMENTS,   ///< Choose the groups.
	WID_AT_DEST = WID_AT_GROUPS + ASSET_VEHICLE_DEPARTMENTS,       ///< Who gets the property.
	WID_AT_AMOUNT,                         ///< Capital or price.
	WID_AT_DEBT,                           ///< Loan which goes along.
	WID_AT_SUMMARY,                        ///< What the selection does.
	WID_AT_EXECUTE,                        ///< Do it.
	WID_AT_CLEAR,                          ///< Forget the selection.
	WID_AT_LIST,                           ///< Offers and access agreements.
	WID_AT_SCROLLBAR,                      ///< Scrollbar of the list.
	WID_AT_ACCEPT,                         ///< Accept the selected offer.
	WID_AT_REJECT,                         ///< Refuse the selected offer.
	WID_AT_CANCEL,                         ///< Withdraw the selected offer.
	WID_AT_FILL_GAPS,                      ///< Whether gaps in the track are closed.
	WID_AT_SECTIONS,                       ///< Choose track sections which were left behind.
	WID_AT_FILL,                           ///< Empty cells of departments without vehicles.
	WID_AT_FILL_END = WID_AT_FILL + 3,     ///< Last empty cell.
};

#endif /* WIDGETS_ASSET_TRANSFER_WIDGET_H */
