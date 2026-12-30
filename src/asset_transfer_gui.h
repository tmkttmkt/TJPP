/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file asset_transfer_gui.h Window and map highlight for moving property between companies. */

#ifndef ASSET_TRANSFER_GUI_H
#define ASSET_TRANSFER_GUI_H

#include "tile_type.h"

struct AssetOffer;

/** How a tile is marked while the asset transfer window is open. */
enum class AssetHighlight : uint8_t {
	None,  ///< Not marked.
	Moves, ///< The tile moves.
	Along, ///< The tile moves along with its station, which another department decides about.
	Stays, ///< Selected but stays with its station, or track which is cut off.
	Filled, ///< Added to close a gap.
};

AssetHighlight GetAssetTransferHighlight(TileIndex tile);
void ShowGroupManagementWindow();
void AddAssetOfferNews(const AssetOffer &offer);

#endif /* ASSET_TRANSFER_GUI_H */
