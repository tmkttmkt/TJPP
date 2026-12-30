/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file asset_transfer.h Moving part of the property of a company to a new subsidiary or another company. */

#ifndef ASSET_TRANSFER_H
#define ASSET_TRANSFER_H

#include "asset_transfer_type.h"
#include "command_type.h"
#include "group_type.h"
#include "money_type.h"
#include "share_type.h"
#include "station_type.h"
#include "tile_type.h"
#include "vehicle_type.h"
#include <functional>
#include <map>
#include <set>

/** Parts of a tile which can have owners of their own. */
static constexpr uint8_t ASSET_PART_TILE = 1; ///< The owner of the tile itself: rail, station, depot, water, object.
static constexpr uint8_t ASSET_PART_ROAD = 2; ///< The owner of the road.
static constexpr uint8_t ASSET_PART_TRAM = 4; ///< The owner of the tram track.

/** A station or waypoint the selection touches. */
struct AssetStation {
	StationID station{};                 ///< The station or waypoint.
	AssetDepartment decides{};           ///< Department whose selection decides about it, see #GetAssetStationDepartment.
	bool moves = false;                  ///< Whether it is moved.
	uint8_t departments = 0;             ///< Departments it has parts of, as bits.
};

/** An agreement a transfer needs. */
struct AssetAgreement {
	CompanyID first{};  ///< One company.
	CompanyID second{}; ///< The other one, #ASSET_NEW_COMPANY for the subsidiary which is about to be founded.
	uint8_t types = 0;  ///< Vehicle types as bits.
};

/** Stands for the company which a spin-off founds, before it exists. */
static constexpr CompanyID ASSET_NEW_COMPANY{static_cast<uint8_t>(MAX_COMPANIES)};

/** Everything a transfer does, worked out before doing any of it. */
struct AssetTransferPlan {
	CompanyID giver{};                     ///< Company which gives the property.
	CompanyID receiver = ASSET_NEW_COMPANY; ///< Company which gets it.

	std::map<TileIndex, uint8_t> tiles;    ///< Tiles which move, with the parts which move.
	std::vector<AssetStation> stations;    ///< Stations and waypoints which have parts in the selection.
	std::vector<VehicleID> vehicles;       ///< First vehicles of the chains which move.
	std::vector<GroupID> moved_groups;     ///< Groups which move as they are.
	std::vector<GroupID> copied_groups;    ///< Groups of which the receiver gets a copy, parents first.
	std::vector<AssetAgreement> agreements; ///< Agreements to add.

	std::set<TileIndex> filled;    ///< Tiles of #tiles which were added to close gaps.
	std::set<TileIndex> left_over; ///< Tiles of track which stays and is worth a look.
	uint open_gaps = 0;      ///< Gaps which stay because closing them was turned off.
	uint dead_ends = 0;      ///< Sections without station or depot left behind at the end of moving track.
	uint shared_sections = 0; ///< Cut off sections which stay because a third company is connected to them.
	uint station_sections = 0; ///< Track with a station or depot which is connected to the moving track more than once.
	uint kept_out_sections = 0; ///< Gaps which stay because an area was taken out of the selection there.
	uint stray_sections = 0; ///< Moving track which gets the receiver no station or depot.
	uint blocked_sections = 0; ///< Gaps which stay because other track shares a tile, bridge or waypoint with them.
	uint stale_sections = 0; ///< Chosen sections which are no longer left over track.

	Money vehicle_value = 0;        ///< What the moved vehicles sell for.
	Money infrastructure_value = 0; ///< What building the moved property would cost now.
	Money yearly_profit = 0;        ///< Profit of the moved vehicles in a year.
	Money value = 0;                ///< What all of it is worth to the share system.
	Money price = 0;                ///< What the receiver pays for it.
	Money capital = 0;              ///< What a new subsidiary gets on top.
	Money debt = 0;                 ///< Loan of the giver which the receiver takes over.
	Money giver_payment = 0;        ///< Payment of the giver to the stock market.
	Money receiver_payment = 0;     ///< Payment of the receiver to the stock market.
	uint32_t profit_share = 0;      ///< Part of the earnings of the giver which moves, in thousandths.
	uint64_t signature = 0;         ///< Sum over what moves.

	/** Whether there is anything to move. */
	bool IsEmpty() const { return this->tiles.empty() && this->vehicles.empty() && this->moved_groups.empty() && this->copied_groups.empty(); }
};

Money GetAssetTileValue(TileIndex tile, uint8_t parts);
void AddAssetPropertyValues(std::span<Money> values);

static constexpr uint ASSET_MAP_PARTS = 64; ///< Parts a scan of the whole map is split into.

/** Track of a company without station or depot which other companies are connected to in several places. */
struct AssetTrackSection {
	AssetSection section; ///< What to select to move it.
	uint size = 0;        ///< Number of tiles.
	CompanyID company{};  ///< Company with the most connections.
};

void ForEachAssetMapPart(const std::function<void(uint part, TileIndex begin, TileIndex end)> &work);
AssetDepartment GetAssetStationDepartment(StationID station);
uint8_t GetAssetStationTileDepartments(TileIndex tile);
AssetDepartment GetAssetVehicleDepartment(const struct Vehicle *v);
std::vector<AssetTrackSection> FindAssetSections(CompanyID company);
bool HasAssetSectionTrack(const AssetSection &section, CompanyID company);
CommandCost PlanAssetTransfer(AssetTransferPlan &plan, CompanyID giver, CompanyID receiver, Money amount, const AssetSelection &selection, Money debt = 0);

#endif /* ASSET_TRANSFER_H */
