/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file asset_transfer.cpp Moving part of the property of a company to a new subsidiary or another company. */

#include "stdafx.h"
#include "asset_transfer.h"
#include "asset_transfer_cmd.h"
#include "aircraft.h"
#include "asset_transfer_gui.h"
#include "autoreplace_base.h"
#include "autoreplace_func.h"
#include "command_func.h"
#include "company_base.h"
#include "company_func.h"
#include "company_gui.h"
#include "core/math_func.hpp"
#include "depot_base.h"
#include "depot_map.h"
#include "economy_func.h"
#include "core/format.hpp"
#include "group.h"
#include "infrastructure_func.h"
#include "newgrf_object.h"
#include "newgrf_roadstop.h"
#include "object_base.h"
#include "object_map.h"
#include "order_backup.h"
#include "order_base.h"
#include "pathfinder/yapf/yapf_cache.h"
#include "rail.h"
#include "rail_map.h"
#include "road_layout_func.h"
#include "road_map.h"
#include "roadstop_base.h"
#include "roadveh.h"
#include "share_base.h"
#include "share_func.h"
#include "share_gui.h"
#include "signal_func.h"
#include "ship.h"
#include "station_base.h"
#include "station_map.h"
#include "tbtr_template_vehicle.h"
#include "tile_cmd.h"
#include "track_func.h"
#include "train.h"
#include "tunnelbridge.h"
#include "tunnelbridge_map.h"
#include "vehicle_func.h"
#include "water_map.h"
#include "waypoint_base.h"
#include "window_func.h"
#include "thread.h"

#include "table/strings.h"

#include <set>

#include <atomic>
#include <unordered_set>

#include "safeguards.h"

/* Selection. */

/**
 * Test whether a tile is part of the selected land of a department.
 * @param d The department.
 * @param tile The tile.
 * @return True if it is selected.
 */
bool AssetSelection::IsTileSelected(AssetDepartment d, TileIndex tile) const
{
	const AssetLandSelection &land = this->Land(d);
	if (land.mode == AssetSelectMode::All) return true;
	if (land.mode != AssetSelectMode::Some) return false;

	/* The last area which has the tile decides. */
	for (auto it = land.areas.rbegin(); it != land.areas.rend(); ++it) {
		const uint x = TileX(tile);
		const uint y = TileY(tile);
		if (x < std::min(TileX(it->start), TileX(it->end)) || x > std::max(TileX(it->start), TileX(it->end))) continue;
		if (y < std::min(TileY(it->start), TileY(it->end)) || y > std::max(TileY(it->start), TileY(it->end))) continue;
		return !it->subtract;
	}
	return false;
}

/**
 * Test whether the selection explicitly leaves a tile out: the last area of the department which has it takes it out.
 * @param d The department.
 * @param tile The tile.
 * @return True if it was taken out.
 */
bool AssetSelection::IsTileSubtracted(AssetDepartment d, TileIndex tile) const
{
	const AssetLandSelection &land = this->Land(d);
	if (land.mode != AssetSelectMode::Some || this->IsTileSelected(d, tile)) return false;
	const uint x = TileX(tile);
	const uint y = TileY(tile);
	return std::ranges::any_of(land.areas, [&](const AssetArea &area) {
		return area.subtract && x >= std::min(TileX(area.start), TileX(area.end)) && x <= std::max(TileX(area.start), TileX(area.end)) &&
				y >= std::min(TileY(area.start), TileY(area.end)) && y <= std::max(TileY(area.start), TileY(area.end));
	});
}

/* Old offers start directly with a rail mode (0..2) and have six land departments. */
static constexpr uint8_t ASSET_SELECTION_V2 = 0xF2;
/* As V2, followed by the flags and sections of the track. Without either a selection is stored as V2. */
static constexpr uint8_t ASSET_SELECTION_V3 = 0xF3;

void AssetSelection::Serialise(BufferSerialisationRef buffer) const
{
	const bool track = !this->legacy_stops && (this->fill_gaps || !this->sections.empty());
	if (!this->legacy_stops) buffer.Send_uint8(track ? ASSET_SELECTION_V3 : ASSET_SELECTION_V2);
	for (size_t i = 0; i < this->land.size(); ++i) {
		if (this->legacy_stops && i == to_underlying(AssetDepartment::Stops)) continue;
		const AssetLandSelection &land = this->land[i];
		buffer.Send_uint8(to_underlying(land.mode));
		if (land.mode != AssetSelectMode::Some) continue;
		buffer.Send_uint16(static_cast<uint16_t>(land.areas.size()));
		for (const AssetArea &area : land.areas) {
			buffer.Send_uint32(area.start.base());
			buffer.Send_uint32(area.end.base());
			buffer.Send_uint8(area.subtract ? 1 : 0);
		}
	}
	for (const AssetVehicleSelection &vehicles : this->vehicles) {
		buffer.Send_uint8(to_underlying(vehicles.mode));
		if (vehicles.mode != AssetSelectMode::Some) continue;
		buffer.Send_uint8(vehicles.ungrouped ? 1 : 0);
		buffer.Send_uint16(static_cast<uint16_t>(vehicles.groups.size()));
		for (GroupID group : vehicles.groups) buffer.Send_uint32(group.base());
	}
	if (!track) return;
	buffer.Send_uint8(this->fill_gaps ? 1 : 0);
	buffer.Send_uint16(static_cast<uint16_t>(this->sections.size()));
	for (const AssetSection &section : this->sections) {
		buffer.Send_uint8(to_underlying(section.department));
		buffer.Send_uint32(section.tile.base());
	}
}

bool AssetSelection::Deserialise(DeserialisationBuffer &buffer, StringValidationSettings)
{
	auto fail = [&buffer]() {
		buffer.RaiseRecvError();
		return false;
	};
	const uint8_t first = buffer.Recv_uint8();
	this->legacy_stops = first != ASSET_SELECTION_V2 && first != ASSET_SELECTION_V3;
	this->fill_gaps = false;
	this->sections.clear();
	for (size_t i = 0; i < this->land.size(); ++i) {
		AssetLandSelection &land = this->land[i];
		if (this->legacy_stops && i == to_underlying(AssetDepartment::Stops)) {
			land = this->Land(AssetDepartment::Road);
			continue;
		}
		land = {};
		land.mode = static_cast<AssetSelectMode>(this->legacy_stops && i == 0 ? first : buffer.Recv_uint8());
		if (land.mode >= AssetSelectMode::End) return fail();
		if (land.mode != AssetSelectMode::Some) continue;
		const size_t count = buffer.Recv_uint16();
		if (count > MAX_ASSET_RECTS) return fail();
		land.areas.resize(count);
		for (AssetArea &area : land.areas) {
			area.start = TileIndex{buffer.Recv_uint32()};
			area.end = TileIndex{buffer.Recv_uint32()};
			area.subtract = buffer.Recv_uint8() != 0;
		}
	}
	for (AssetVehicleSelection &vehicles : this->vehicles) {
		vehicles = {};
		vehicles.mode = static_cast<AssetSelectMode>(buffer.Recv_uint8());
		if (vehicles.mode >= AssetSelectMode::End) return fail();
		if (vehicles.mode != AssetSelectMode::Some) continue;
		vehicles.ungrouped = buffer.Recv_uint8() != 0;
		const size_t count = buffer.Recv_uint16();
		if (count > MAX_ASSET_GROUPS) return fail();
		vehicles.groups.resize(count);
		for (GroupID &group : vehicles.groups) group = GroupID{static_cast<GroupID::BaseType>(buffer.Recv_uint32())};
	}
	if (first != ASSET_SELECTION_V3) return true;
	this->fill_gaps = buffer.Recv_uint8() != 0;
	const size_t count = buffer.Recv_uint16();
	if (count > MAX_ASSET_SECTIONS) return fail();
	this->sections.resize(count);
	for (AssetSection &section : this->sections) {
		section.department = static_cast<AssetDepartment>(buffer.Recv_uint8());
		if (section.department != AssetDepartment::Rail && section.department != AssetDepartment::Tram) return fail();
		section.tile = TileIndex{buffer.Recv_uint32()};
	}
	return true;
}

void AssetSelection::fmt_format_value(format_target &buf) const
{
	buf.append("land:");
	for (const AssetLandSelection &land : this->land) buf.format(" {}/{}", to_underlying(land.mode), land.areas.size());
	buf.append(", vehicles:");
	for (const AssetVehicleSelection &vehicles : this->vehicles) buf.format(" {}/{}", to_underlying(vehicles.mode), vehicles.groups.size());
	buf.format(", fill: {}, sections: {}", this->fill_gaps, this->sections.size());
}

/* Departments. */

static AssetDepartment GetRoadTramDepartment(RoadTramType rtt)
{
	return rtt == RoadTramType::Tram ? AssetDepartment::Tram : AssetDepartment::Road;
}

/**
 * The department of the owner of the road or of the tram track of a tile. Where there is only one of the two, the owner
 * of the missing one goes with it.
 */
static AssetDepartment GetRoadOwnerDepartment(TileIndex tile, RoadTramType rtt)
{
	if (!HasTileRoadType(tile, rtt)) rtt = rtt == RoadTramType::Road ? RoadTramType::Tram : RoadTramType::Road;
	return GetRoadTramDepartment(rtt);
}

/** The department of a road depot, or of the structure of a road bridge or tunnel. */
static AssetDepartment GetRoadStructureDepartment(TileIndex tile)
{
	return HasTileRoadType(tile, RoadTramType::Road) ? AssetDepartment::Road : AssetDepartment::Tram;
}

/**
 * The department whose selection decides whether a station or waypoint moves. A station with several kinds of parts has
 * one owner, so the first of these decides: airport, railway, dock, tram stop, bus or lorry stop.
 * @param id The station or waypoint.
 * @return The department.
 */
AssetDepartment GetAssetStationDepartment(StationID id)
{
	const BaseStation *bst = BaseStation::Get(id);
	if (bst->facilities.Test(StationFacility::Airport)) return AssetDepartment::Air;
	if (bst->facilities.Test(StationFacility::Train)) return AssetDepartment::Rail;
	if (bst->facilities.Test(StationFacility::Dock)) return AssetDepartment::Water;

	if (Station::IsExpected(bst)) {
		const Station *st = Station::From(bst);
		for (const RoadStop *head : {st->bus_stops, st->truck_stops}) {
			for (const RoadStop *rs = head; rs != nullptr; rs = rs->next) {
				if (HasTileRoadType(rs->xy, RoadTramType::Tram)) return AssetDepartment::Tram;
			}
		}
	} else {
		for (TileIndex tile : Waypoint::From(bst)->road_waypoint_area) {
			if (IsTileType(tile, TileType::Station) && IsRoadWaypoint(tile) && GetStationIndex(tile) == id &&
					HasTileRoadType(tile, RoadTramType::Tram)) return AssetDepartment::Tram;
		}
	}
	return Station::IsExpected(bst) ? AssetDepartment::Stops : AssetDepartment::Road;
}

/** The department of a vehicle. */
AssetDepartment GetAssetVehicleDepartment(const Vehicle *v)
{
	switch (v->type) {
		case VehicleType::Train: return AssetDepartment::Rail;
		case VehicleType::Road: return RoadTypeIsTram(RoadVehicle::From(v)->roadtype) ? AssetDepartment::Tram : AssetDepartment::Road;
		case VehicleType::Ship: return AssetDepartment::Water;
		case VehicleType::Aircraft: return AssetDepartment::Air;
		default: NOT_REACHED();
	}
}

static VehicleType GetAssetDepartmentVehicleType(AssetDepartment d)
{
	switch (d) {
		case AssetDepartment::Rail: return VehicleType::Train;
		case AssetDepartment::Tram:
		case AssetDepartment::Road: return VehicleType::Road;
		case AssetDepartment::Water: return VehicleType::Ship;
		case AssetDepartment::Air: return VehicleType::Aircraft;
		default: NOT_REACHED();
	}
}

/** Test whether a chain of vehicles belongs to the list of vehicles of its company: the engine or a set of free wagons. */
static bool IsAssetVehicleHead(const Vehicle *v)
{
	if (!IsCompanyBuildableVehicleType(v) || v->Previous() != nullptr || HasBit(v->subtype, GVSF_VIRTUAL)) return false;
	return v->IsPrimaryVehicle() || (v->type == VehicleType::Train && Train::From(v)->IsFreeWagon());
}

/* Planning: tiles. */

/** Stations which have tiles owned by the giver, with their tiles. */
using AssetStationTiles = std::map<StationID, std::vector<TileIndex>>;

/** Department of a tile of a station. A road stop with both is a tram stop. */
uint8_t GetAssetStationTileDepartments(TileIndex tile)
{
	uint8_t result = 0;
	switch (GetStationType(tile)) {
		case StationType::Rail:
		case StationType::RailWaypoint:
			SetBit(result, to_underlying(AssetDepartment::Rail));
			break;
		case StationType::Airport:
			SetBit(result, to_underlying(AssetDepartment::Air));
			break;
		case StationType::Dock:
		case StationType::Buoy:
			SetBit(result, to_underlying(AssetDepartment::Water));
			break;
		case StationType::Bus:
		case StationType::Truck:
		case StationType::RoadWaypoint:
			SetBit(result, to_underlying(HasTileRoadType(tile, RoadTramType::Tram) ? AssetDepartment::Tram :
					IsRoadWaypoint(tile) ? AssetDepartment::Road : AssetDepartment::Stops));
			break;
		default:
			break;
	}
	return result;
}

/** Select the road and tram parts of a tile which belong to the giver and to selected departments. */
static uint8_t SelectRoadParts(const AssetSelection &selection, TileIndex tile, CompanyID giver)
{
	uint8_t parts = 0;
	for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
		if (GetRoadOwner(tile, rtt) != giver) continue;
		if (selection.IsTileSelected(GetRoadOwnerDepartment(tile, rtt), tile)) parts |= rtt == RoadTramType::Tram ? ASSET_PART_TRAM : ASSET_PART_ROAD;
	}
	return parts;
}

/** All road and tram parts of a tile which belong to a company. */
static uint8_t GetRoadPartsOf(TileIndex tile, CompanyID company)
{
	uint8_t parts = 0;
	if (GetRoadOwner(tile, RoadTramType::Road) == company) parts |= ASSET_PART_ROAD;
	if (GetRoadOwner(tile, RoadTramType::Tram) == company) parts |= ASSET_PART_TRAM;
	return parts;
}

/** What one part of the map holds of a selection. */
struct AssetTilesFound {
	std::vector<std::pair<TileIndex, uint8_t>> tiles;      ///< Tiles and their parts which move.
	std::vector<std::pair<StationID, TileIndex>> stations; ///< Tiles of stations of the giver.
};

/** Find the tiles of the selection in a range of the map. Runs on several threads, so it must only read. */
static void FindAssetTiles(AssetTilesFound &found, CompanyID giver, const AssetSelection &selection, TileIndex begin, TileIndex end)
{
	auto add = [&](TileIndex tile, uint8_t parts) {
		if (parts != 0) found.tiles.emplace_back(tile, parts);
	};
	std::set<const Object *> objects;

	for (TileIndex tile = begin; tile < end; ++tile) {
		switch (GetTileType(tile)) {
			case TileType::Railway:
				if (IsTileOwner(tile, giver) && selection.IsTileSelected(AssetDepartment::Rail, tile)) add(tile, ASSET_PART_TILE);
				break;

			case TileType::Road:
				if (IsRoadDepot(tile)) {
					if (IsTileOwner(tile, giver) && selection.IsTileSelected(GetRoadStructureDepartment(tile), tile)) {
						add(tile, ASSET_PART_TILE | GetRoadPartsOf(tile, giver));
					}
					break;
				}
				if (IsLevelCrossing(tile) && IsTileOwner(tile, giver) && selection.IsTileSelected(AssetDepartment::Rail, tile)) add(tile, ASSET_PART_TILE);
				add(tile, SelectRoadParts(selection, tile, giver));
				break;

			case TileType::Station: {
				const BaseStation *st = BaseStation::GetByTile(tile);
				/* A public road through a stop can move independently of the station. Older offers
				 * bundled the giver's own stops with all their underlying roads and tracks. */
				if (IsDriveThroughStopTile(tile) && (!selection.legacy_stops || st->owner != giver)) {
					add(tile, SelectRoadParts(selection, tile, giver));
				}
				if (st->owner == giver) {
					found.stations.emplace_back(st->index, tile);
					break;
				}
				/* Buoys have no owner, the water below them has. */
				if (IsBuoy(tile) && IsTileOwner(tile, giver) && selection.IsTileSelected(AssetDepartment::Water, tile)) add(tile, ASSET_PART_TILE);
				break;
			}

			case TileType::TunnelBridge: {
				const TileIndex other = GetOtherTunnelBridgeEnd(tile);
				if (other < tile) break; // Both ends are dealt with at the first one.
				const std::array<TileIndex, 2> ends{tile, other};
				const TransportType transport = GetTunnelBridgeTransportType(tile);
				if (transport != TransportType::Road) {
					const AssetDepartment d = transport == TransportType::Rail ? AssetDepartment::Rail : AssetDepartment::Water;
					if (!selection.IsTileSelected(d, tile) && !selection.IsTileSelected(d, other)) break;
					for (TileIndex end : ends) {
						if (IsTileOwner(end, giver)) add(end, ASSET_PART_TILE);
					}
					break;
				}
				for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
					const AssetDepartment d = GetRoadOwnerDepartment(tile, rtt);
					if (!selection.IsTileSelected(d, tile) && !selection.IsTileSelected(d, other)) continue;
					for (TileIndex end : ends) {
						if (GetRoadOwner(end, rtt) == giver) add(end, rtt == RoadTramType::Tram ? ASSET_PART_TRAM : ASSET_PART_ROAD);
					}
				}
				const AssetDepartment structure = GetRoadStructureDepartment(tile);
				if (!selection.IsTileSelected(structure, tile) && !selection.IsTileSelected(structure, other)) break;
				for (TileIndex end : ends) {
					if (IsTileOwner(end, giver)) add(end, ASSET_PART_TILE);
				}
				break;
			}

			case TileType::Water:
				if (!IsTileOwner(tile, giver) || !selection.IsTileSelected(AssetDepartment::Water, tile)) break;
				add(tile, ASSET_PART_TILE);
				if (IsShipDepot(tile)) add(GetOtherShipDepotTile(tile), ASSET_PART_TILE);
				if (IsLock(tile)) {
					const TileIndexDiff diff = TileOffsByDiagDir(GetLockDirection(tile));
					TileIndex middle = tile;
					if (GetLockPart(tile) == LockPart::Lower) middle += diff;
					if (GetLockPart(tile) == LockPart::Upper) middle -= diff;
					for (TileIndex part : {middle - diff, middle, middle + diff}) {
						if (IsTileOwner(part, giver)) add(part, ASSET_PART_TILE);
					}
				}
				break;

			case TileType::Object: {
				if (!IsTileOwner(tile, giver) || !selection.IsTileSelected(AssetDepartment::Other, tile)) break;
				/* The headquarters stay, and statues belong to their town. */
				const ObjectType type = GetObjectType(tile);
				if (type != OBJECT_OWNED_LAND && type < NEW_OBJECT_OFFSET) break;
				const Object *object = Object::GetByTile(tile);
				/* One tile is enough for the whole object. */
				if (!objects.insert(object).second) break;
				for (TileIndex part : object->location) {
					if (IsTileType(part, TileType::Object) && Object::GetByTile(part) == object && IsTileOwner(part, giver)) add(part, ASSET_PART_TILE);
				}
				break;
			}

			default:
				break;
		}
	}
}

/** Add the tiles of the selection to the plan. */
static void PlanAssetTiles(AssetTransferPlan &plan, const AssetSelection &selection)
{
	/* Only vehicles are selected: there is nothing on the map to look for. */
	if (std::ranges::all_of(selection.land, [](const AssetLandSelection &land) { return land.mode == AssetSelectMode::None; })) return;

	const CompanyID giver = plan.giver;
	auto add = [&](TileIndex tile, uint8_t parts) {
		if (parts != 0) plan.tiles[tile] |= parts;
	};
	AssetStationTiles stations;

	std::vector<AssetTilesFound> found(ASSET_MAP_PARTS);
	ForEachAssetMapPart([&](uint part, TileIndex begin, TileIndex end) {
		FindAssetTiles(found[part], giver, selection, begin, end);
	});
	for (const AssetTilesFound &f : found) {
		for (const auto &[tile, parts] : f.tiles) add(tile, parts);
		for (const auto &[station, tile] : f.stations) stations[station].push_back(tile);
	}

	for (const auto &[id, tiles] : stations) {
		AssetStation entry;
		entry.station = id;
		entry.decides = GetAssetStationDepartment(id);

		bool touched = false;
		for (TileIndex tile : tiles) {
			const uint8_t departments = GetAssetStationTileDepartments(tile);
			entry.departments |= departments;
			for (uint8_t bit : SetBitIterator(departments)) {
				if (selection.IsTileSelected(static_cast<AssetDepartment>(bit), tile)) touched = true;
			}
			if (selection.IsTileSelected(entry.decides, tile)) entry.moves = true;
		}
		if (!touched && !entry.moves) continue;

		if (entry.moves) {
			for (TileIndex tile : tiles) {
				uint8_t parts = ASSET_PART_TILE;
				/* A bay has no independent road which could survive removal of the stop. */
				if (IsBayRoadStopTile(tile) || (selection.legacy_stops && IsAnyRoadStop(tile))) parts |= GetRoadPartsOf(tile, giver);
				add(tile, parts);
			}
		}
		plan.stations.push_back(entry);
	}
}

/* Planning: track which would be cut off. */

/** Test whether a tile has track of a railway. */
static TrackdirBits GetRailTrackdirs(TileIndex tile)
{
	return GetTileTrackStatus(tile, TransportType::Rail, 0).trackdirs;
}

/** Whether a side of a tile leads into the bridge or tunnel which starts there. */
static bool IsAssetLinkSide(TileIndex tile, DiagDirection side)
{
	return IsTileType(tile, TileType::TunnelBridge) && GetTunnelBridgeDirection(tile) == side;
}

/**
 * Call a function for every tile whose track continues the track of a tile.
 * Signals, track types and the direction of travel are not looked at.
 */
template <typename F>
static void ForEachRailNeighbour(TileIndex tile, F func)
{
	uint seen = 0;
	for (Trackdir td : SetTrackdirBitIterator(GetRailTrackdirs(tile))) {
		const DiagDirection exit = TrackdirToExitdir(td);
		if (HasBit(seen, to_underlying(exit))) continue;
		SetBit(seen, to_underlying(exit));

		TileIndex next;
		if (IsAssetLinkSide(tile, exit)) {
			next = GetOtherTunnelBridgeEnd(tile);
		} else {
			if (IsRailDepotTile(tile) && GetRailDepotDirection(tile) != exit) continue;
			next = AddTileIndexDiffCWrap(tile, TileIndexDiffCByDiagDir(exit));
			if (next == INVALID_TILE || !IsValidTile(next)) continue;
			if (IsRailDepotTile(next) && GetRailDepotDirection(next) != ReverseDiagDir(exit)) continue;
			/* A bridge or tunnel cannot be entered from behind: from below the bridge, or from above the tunnel. */
			if (IsAssetLinkSide(next, ReverseDiagDir(exit))) continue;
			if ((GetRailTrackdirs(next) & DiagdirReachesTrackdirs(exit)) == TRACKDIR_BIT_NONE) continue;
		}
		func(next);
	}
}

/** The departments whose track is looked after. */
static constexpr AssetDepartment ASSET_TRACK_DEPARTMENTS[] = {AssetDepartment::Rail, AssetDepartment::Tram};

/** The part of a tile which has the track of a department. */
static uint8_t GetAssetTrackPart(AssetDepartment d)
{
	return d == AssetDepartment::Rail ? ASSET_PART_TILE : ASSET_PART_TRAM;
}

/** Whether a tile is of a kind which can have track. */
static bool MayHaveAssetTrack(TileIndex tile)
{
	const TileType type = GetTileType(tile);
	return type == TileType::Railway || type == TileType::Road || type == TileType::Station || type == TileType::TunnelBridge;
}

/** Owner of the track of a department on a tile, or #INVALID_OWNER if there is none. */
static Owner GetAssetTrackOwner(TileIndex tile, AssetDepartment d)
{
	if (!MayHaveAssetTrack(tile)) return INVALID_OWNER;
	if (d == AssetDepartment::Rail) return GetRailTrackdirs(tile) == TRACKDIR_BIT_NONE ? INVALID_OWNER : GetTileOwner(tile);
	return MayHaveRoad(tile) && HasTileRoadType(tile, RoadTramType::Tram) ? GetRoadOwner(tile, RoadTramType::Tram) : INVALID_OWNER;
}

/**
 * One piece of track across a tile, between two points. Segments are connected where they share a point: an edge
 * between two tiles, the way through a bridge or tunnel, or the middle of a tile with a tramway.
 */
struct AssetSegment {
	TileIndex tile{};  ///< The tile.
	uint8_t id = 0;    ///< Which piece of the tile: the track of a railway, the direction of a tramway.
	std::array<DiagDirection, 2> sides{DiagDirection::Invalid, DiagDirection::Invalid}; ///< Side of each point, if it is on one.
	std::array<uint64_t, 2> points{}; ///< The two points.

	uint64_t Key() const { return static_cast<uint64_t>(this->tile.base()) * 8 + this->id; }
};

/** A number for a point, see #AssetSegment. */
static uint64_t GetAssetPoint(uint x, uint y, uint kind)
{
	return static_cast<uint64_t>(y) << 32 | static_cast<uint64_t>(x) << 3 | kind;
}

/** The point on a side of a tile. */
static uint64_t GetAssetSidePoint(TileIndex tile, DiagDirection side)
{
	if (IsAssetLinkSide(tile, side)) {
		const TileIndex first = std::min(tile, GetOtherTunnelBridgeEnd(tile));
		return GetAssetPoint(TileX(first), TileY(first), 2);
	}
	const uint x = TileX(tile);
	const uint y = TileY(tile);
	switch (side) {
		case DiagDirection::NE: return GetAssetPoint(x, y, 0);
		case DiagDirection::SW: return GetAssetPoint(x + 1, y, 0);
		case DiagDirection::NW: return GetAssetPoint(x, y, 1);
		case DiagDirection::SE: return GetAssetPoint(x, y + 1, 1);
		default: NOT_REACHED();
	}
}

/** Call a function for every segment of a department on a tile. */
template <typename F>
static void ForEachAssetSegment(TileIndex tile, AssetDepartment d, F func)
{
	if (!MayHaveAssetTrack(tile)) return;
	AssetSegment segment;
	segment.tile = tile;

	if (d == AssetDepartment::Rail) {
		const TrackdirBits trackdirs = GetRailTrackdirs(tile);
		if (trackdirs == TRACKDIR_BIT_NONE) return;
		for (Track track : SetTrackBitIterator(TrackdirBitsToTrackBits(trackdirs))) {
			const Trackdir td = TrackToTrackdir(track);
			const std::array<DiagDirection, 2> exits{TrackdirToExitdir(td), TrackdirToExitdir(ReverseTrackdir(td))};
			segment.id = static_cast<uint8_t>(track);
			for (uint i = 0; i < 2; i++) {
				if (IsRailDepotTile(tile) && exits[i] != GetRailDepotDirection(tile)) {
					/* The back of a depot leads nowhere. */
					segment.sides[i] = DiagDirection::Invalid;
					segment.points[i] = GetAssetPoint(TileX(tile), TileY(tile), 4);
				} else {
					segment.sides[i] = exits[i];
					segment.points[i] = GetAssetSidePoint(tile, exits[i]);
				}
			}
			func(segment);
		}
		return;
	}

	if (!MayHaveRoad(tile) || !HasTileRoadType(tile, RoadTramType::Tram)) return;
	/* A custom bridge head only leads over the bridge if it has the road piece for it. */
	const bool straight = IsTileType(tile, TileType::TunnelBridge) && !IsRoadCustomBridgeHeadTile(tile);
	const RoadBits bits = GetAnyRoadBits(tile, RoadTramType::Tram, straight);
	for (DiagDirection dir = DiagDirection::Begin; dir < DiagDirection::End; dir++) {
		if ((bits & DiagDirToRoadBits(dir)) == RoadBits{}) continue;
		segment.id = static_cast<uint8_t>(to_underlying(dir));
		segment.sides = {DiagDirection::Invalid, dir};
		segment.points = {GetAssetPoint(TileX(tile), TileY(tile), 3), GetAssetSidePoint(tile, dir)};
		func(segment);
	}
}

/** Call a function for every segment which shares a point with a segment. */
template <typename F>
static void ForEachAssetJoin(const AssetSegment &segment, uint end, AssetDepartment d, F func)
{
	const uint64_t point = segment.points[end];
	auto match = [&](TileIndex tile) {
		ForEachAssetSegment(tile, d, [&](const AssetSegment &other) {
			if (other.Key() != segment.Key() && (other.points[0] == point || other.points[1] == point)) func(other);
		});
	};

	match(segment.tile);
	const DiagDirection side = segment.sides[end];
	if (side == DiagDirection::Invalid) return;
	if (IsAssetLinkSide(segment.tile, side)) {
		match(GetOtherTunnelBridgeEnd(segment.tile));
		return;
	}
	const TileIndex next = AddTileIndexDiffCWrap(segment.tile, TileIndexDiffCByDiagDir(side));
	if (next != INVALID_TILE && IsValidTile(next)) match(next);
}

/** Test whether a company has something on a tile which its track is there for: a station, a stop or a depot. */
static bool HasAssetFacility(TileIndex tile, AssetDepartment d, CompanyID company)
{
	const bool facility = d == AssetDepartment::Rail ? IsRailDepotTile(tile) || IsRailStationTile(tile) :
			IsRoadDepotTile(tile) || (IsTileType(tile, TileType::Station) && !IsRoadWaypoint(tile));
	return facility && IsTileOwner(tile, company);
}

/** A connected piece of the track of one company which does not move. */
struct AssetPiece {
	std::vector<AssetSegment> segments; ///< Its segments.
	std::set<uint64_t> moving;          ///< Points where it meets moving track.
	std::map<CompanyID, std::set<uint64_t>> others; ///< Points where it meets track of other companies.
	std::set<TileIndex> moving_border;  ///< Its own tiles which meet moving track.
	bool facility = false;              ///< Whether it has a station or depot.

	void InsertTiles(std::set<TileIndex> &tiles) const
	{
		for (const AssetSegment &segment : this->segments) tiles.insert(segment.tile);
	}
};

/**
 * Follow the track of a company from a segment.
 * @param start Segment of the company.
 * @param d Department of the track.
 * @param owner The company.
 * @param moves Test whether the track of a tile is moving. Such tiles are not part of the piece.
 * @param[in,out] visited Segments which belong to a piece already.
 */
template <typename F>
static AssetPiece CollectAssetPiece(const AssetSegment &start, AssetDepartment d, CompanyID owner, F moves, std::unordered_set<uint64_t> &visited)
{
	AssetPiece piece;
	std::vector<AssetSegment> todo{start};
	visited.insert(start.Key());
	while (!todo.empty()) {
		const AssetSegment segment = todo.back();
		todo.pop_back();
		piece.segments.push_back(segment);
		if (HasAssetFacility(segment.tile, d, owner)) piece.facility = true;
		for (uint end = 0; end < 2; end++) {
			ForEachAssetJoin(segment, end, d, [&](const AssetSegment &next) {
				if (moves(next.tile)) {
					piece.moving.insert(segment.points[end]);
					piece.moving_border.insert(segment.tile);
					return;
				}
				const Owner other = GetAssetTrackOwner(next.tile, d);
				if (other == owner) {
					if (visited.insert(next.Key()).second) todo.push_back(next);
				} else if (Company::IsValidID(other)) {
					piece.others[other].insert(segment.points[end]);
				}
			});
		}
	}
	return piece;
}

/**
 * The segments of a piece which lie on a way from one of its ends to another one: those in a common cycle with a point
 * which stands for all ends. Dead ends, and loops which hang on a single point, are not among them.
 */
static std::vector<AssetSegment> FindAssetLinks(const AssetPiece &piece, const std::set<uint64_t> &ends)
{
	/* The graph of the points; point 0 is joined to every end. */
	std::map<uint64_t, uint> index;
	std::vector<std::vector<std::pair<uint, uint>>> joins(1); // Other point and edge.
	uint edges = 0;
	auto vertex = [&](uint64_t point) {
		auto [it, added] = index.try_emplace(point, static_cast<uint>(joins.size()));
		if (added) joins.emplace_back();
		return it->second;
	};
	auto connect = [&](uint a, uint b) {
		joins[a].emplace_back(b, edges);
		joins[b].emplace_back(a, edges);
		edges++;
	};
	for (const AssetSegment &segment : piece.segments) {
		const uint a = vertex(segment.points[0]);
		connect(a, vertex(segment.points[1]));
	}
	for (uint64_t end : ends) connect(0, vertex(end));

	/* Biconnected components, without recursion as pieces can be long. */
	struct Frame {
		uint at;   ///< Point.
		uint via;  ///< Edge it was reached by.
		uint next; ///< Next of its edges to look at.
	};
	std::vector<uint> depth(joins.size(), 0), low(joins.size(), 0);
	std::vector<uint> path; // Edges of the blocks which are not complete.
	std::vector<Frame> frames{{0, UINT_MAX, 0}};
	std::vector<AssetSegment> result;
	uint time = 1;
	depth[0] = low[0] = time;
	while (!frames.empty()) {
		Frame &frame = frames.back();
		if (frame.next < joins[frame.at].size()) {
			const auto [to, edge] = joins[frame.at][frame.next++];
			if (edge == frame.via) continue;
			if (depth[to] == 0) {
				depth[to] = low[to] = ++time;
				path.push_back(edge);
				frames.push_back({to, edge, 0});
			} else if (depth[to] < depth[frame.at]) {
				path.push_back(edge);
				low[frame.at] = std::min(low[frame.at], depth[to]);
			}
			continue;
		}

		const Frame done = frame;
		frames.pop_back();
		if (frames.empty()) break;
		const uint parent = frames.back().at;
		low[parent] = std::min(low[parent], low[done.at]);
		if (low[done.at] < depth[parent]) continue;

		auto from = path.end();
		do { --from; } while (*from != done.via);
		if (path.end() - from > 1 && std::any_of(from, path.end(), [&](uint e) { return e >= piece.segments.size(); })) {
			for (auto it = from; it != path.end(); ++it) {
				if (*it < piece.segments.size()) result.push_back(piece.segments[*it]);
			}
		}
		path.erase(from, path.end());
	}
	return result;
}

/** The tiles which only move together with a tile: both ends of a bridge or tunnel, and all of a waypoint. */
static std::vector<TileIndex> GetAssetUnit(TileIndex tile, CompanyID giver)
{
	if (IsTileType(tile, TileType::TunnelBridge)) return {tile, GetOtherTunnelBridgeEnd(tile)};
	if (IsTileType(tile, TileType::Station)) {
		const BaseStation *st = BaseStation::GetByTile(tile);
		if (st->owner == giver && !Station::IsExpected(st)) {
			const Waypoint *wp = Waypoint::From(st);
			std::vector<TileIndex> result{tile};
			for (const TileArea &area : {wp->train_station, wp->road_waypoint_area}) {
				if (area.tile == INVALID_TILE) continue;
				for (TileIndex part : area) {
					if (part != tile && IsTileType(part, TileType::Station) && GetStationIndex(part) == wp->index) result.push_back(part);
				}
			}
			return result;
		}
	}
	return {tile};
}

/**
 * Test whether all of a tile may go with the given segments: one of them is on it, and every other segment of the
 * company on the tile is joined to one of them there. A second track across the tile would be taken along otherwise.
 */
static bool IsAssetTileCovered(TileIndex tile, AssetDepartment d, CompanyID owner, const std::unordered_set<uint64_t> &going)
{
	if (GetAssetTrackOwner(tile, d) != owner) return true;
	std::vector<AssetSegment> waiting;
	std::set<uint64_t> points;
	ForEachAssetSegment(tile, d, [&](const AssetSegment &segment) {
		if (going.contains(segment.Key())) {
			points.insert(segment.points.begin(), segment.points.end());
		} else {
			waiting.push_back(segment);
		}
	});
	if (points.empty()) return false;
	for (;;) {
		const size_t removed = std::erase_if(waiting, [&](const AssetSegment &segment) {
			if (!points.contains(segment.points[0]) && !points.contains(segment.points[1])) return false;
			points.insert(segment.points.begin(), segment.points.end());
			return true;
		});
		if (removed == 0) return waiting.empty();
	}
}

/** Add the track of a department on a tile of the giver to the plan. */
static void AddAssetTrackTile(AssetTransferPlan &plan, TileIndex tile, AssetDepartment d)
{
	if (d == AssetDepartment::Rail) {
		plan.tiles[tile] |= ASSET_PART_TILE;
		return;
	}
	uint8_t parts = 0;
	for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
		if (GetRoadOwner(tile, rtt) != plan.giver || GetRoadOwnerDepartment(tile, rtt) != d) continue;
		parts |= rtt == RoadTramType::Tram ? ASSET_PART_TRAM : ASSET_PART_ROAD;
	}
	/* The structure of a bridge or tunnel which only has trams, and a depot. */
	if ((IsRoadDepotTile(tile) || IsTileType(tile, TileType::TunnelBridge)) && IsTileOwner(tile, plan.giver) &&
			GetRoadStructureDepartment(tile) == d) {
		parts |= ASSET_PART_TILE;
	}
	plan.tiles[tile] |= parts;
}

/** Add tiles of track to the plan. A waypoint among them moves as a whole, like every station. */
static void AddAssetTrack(AssetTransferPlan &plan, const std::set<TileIndex> &tiles, AssetDepartment d)
{
	for (TileIndex tile : tiles) {
		if (IsTileType(tile, TileType::Station)) {
			const BaseStation *st = BaseStation::GetByTile(tile);
			if (st->owner == plan.giver && !Station::IsExpected(st)) {
				auto it = std::ranges::lower_bound(plan.stations, st->index, {}, &AssetStation::station);
				if (it == plan.stations.end() || it->station != st->index) {
					it = plan.stations.insert(it, {st->index, GetAssetStationDepartment(st->index), false, 0});
				}
				it->moves = true;
				SetBit(it->departments, to_underlying(d));
				plan.tiles[tile] |= ASSET_PART_TILE;
			}
		}
		if (GetAssetTrackOwner(tile, d) == plan.giver) AddAssetTrackTile(plan, tile, d);
	}
}

/** A section of track together with all other track which has to move with it. */
struct AssetWholeSection {
	std::set<TileIndex> tiles; ///< Its tiles.
	std::map<CompanyID, std::set<uint64_t>> others; ///< Points where it meets track of other companies.
	bool facility = false; ///< Whether it has a station or depot.

	/** Whether it is track without station or depot which others are connected to in two places or more. */
	bool IsLeftOver() const
	{
		size_t ends = 0;
		for (const auto &[company, points] : this->others) ends += points.size();
		return !this->facility && ends >= 2;
	}
};

static AssetWholeSection CollectAssetSection(TileIndex start, AssetDepartment d, CompanyID owner, std::unordered_set<uint64_t> &visited)
{
	AssetWholeSection result;
	std::vector<TileIndex> todo{start};
	std::set<TileIndex> seen{start};
	while (!todo.empty()) {
		const TileIndex tile = todo.back();
		todo.pop_back();
		if (GetAssetTrackOwner(tile, d) != owner) continue;
		ForEachAssetSegment(tile, d, [&](const AssetSegment &segment) {
			if (visited.contains(segment.Key())) return;
			const AssetPiece piece = CollectAssetPiece(segment, d, owner, [](TileIndex) { return false; }, visited);
			if (piece.facility) result.facility = true;
			for (const auto &[company, points] : piece.others) result.others[company].insert(points.begin(), points.end());
			for (const AssetSegment &part : piece.segments) {
				for (TileIndex unit : GetAssetUnit(part.tile, owner)) {
					result.tiles.insert(unit);
					if (seen.insert(unit).second) todo.push_back(unit);
				}
			}
		});
	}
	return result;
}

/** Test whether a company still has the track of a chosen section. */
bool HasAssetSectionTrack(const AssetSection &section, CompanyID company)
{
	return section.tile.base() < Map::Size() && GetAssetTrackOwner(section.tile, section.department) == company;
}

/** Track which closes a gap, if all of its tiles may move. */
struct AssetGap {
	std::vector<uint64_t> segments; ///< Keys of the segments on the way.
	std::set<TileIndex> tiles;      ///< Tiles which would move.
	std::set<TileIndex> piece;      ///< The whole piece, to show it when it stays.
};

/**
 * Add the chosen sections of track, close the gaps which the selection would leave, and note the other track which is
 * cut off. Only railways and tramways are looked at.
 */
static void PlanAssetTrack(AssetTransferPlan &plan, const AssetSelection &selection)
{
	const CompanyID giver = plan.giver;
	const CompanyID receiver = plan.receiver;

	for (AssetDepartment d : ASSET_TRACK_DEPARTMENTS) {
		auto moves = [&](TileIndex tile) {
			auto it = plan.tiles.find(tile);
			return it != plan.tiles.end() && (it->second & GetAssetTrackPart(d)) != 0;
		};
		auto get_moving = [&]() {
			std::vector<TileIndex> result;
			for (const auto &[tile, parts] : plan.tiles) {
				if ((parts & GetAssetTrackPart(d)) != 0 && GetAssetTrackOwner(tile, d) == giver) result.push_back(tile);
			}
			return result;
		};

		for (const AssetSection &section : selection.sections) {
			if (section.department != d || !HasAssetSectionTrack(section, giver)) continue;
			std::unordered_set<uint64_t> visited;
			const AssetWholeSection whole = CollectAssetSection(section.tile, d, giver, visited);
			if (whole.IsLeftOver()) {
				AddAssetTrack(plan, whole.tiles, d);
			} else {
				plan.stale_sections++;
			}
		}

		/* Closing gaps changes which track is cut off, so look again until nothing is added. */
		for (;;) {
			const std::vector<TileIndex> moving = get_moving();
			if (moving.empty()) break;

			std::unordered_set<uint64_t> visited;
			std::vector<AssetGap> gaps;
			std::set<TileIndex> left_over;
			uint open_gaps = 0, dead_ends = 0, shared = 0, stations = 0, kept_out = 0, blocked = 0;

			auto look_at = [&](const AssetSegment &start) {
				if (moves(start.tile) || visited.contains(start.Key()) || GetAssetTrackOwner(start.tile, d) != giver) return;
				const AssetPiece piece = CollectAssetPiece(start, d, giver, moves, visited);
				if (piece.facility) {
					if (piece.moving.size() >= 2) {
						stations++;
						left_over.insert(piece.moving_border.begin(), piece.moving_border.end());
					}
					return;
				}
				if (std::ranges::any_of(piece.others, [&](const auto &o) { return o.first != receiver; })) {
					shared++;
					piece.InsertTiles(left_over);
					return;
				}
				std::set<uint64_t> ends = piece.moving;
				if (auto it = piece.others.find(receiver); it != piece.others.end()) ends.insert(it->second.begin(), it->second.end());
				const std::vector<AssetSegment> links = ends.size() >= 2 ? FindAssetLinks(piece, ends) : std::vector<AssetSegment>{};
				if (links.empty()) {
					dead_ends++;
					piece.InsertTiles(left_over);
					return;
				}
				AssetGap gap;
				piece.InsertTiles(gap.piece);
				for (const AssetSegment &segment : links) {
					gap.segments.push_back(segment.Key());
					for (TileIndex tile : GetAssetUnit(segment.tile, giver)) gap.tiles.insert(tile);
				}
				if (std::ranges::any_of(gap.tiles, [&](TileIndex tile) { return selection.IsTileSubtracted(d, tile); })) {
					kept_out++;
					piece.InsertTiles(left_over);
					return;
				}
				gaps.push_back(std::move(gap));
			};
			for (TileIndex from : moving) {
				ForEachAssetSegment(from, d, [&](const AssetSegment &segment) {
					for (uint end = 0; end < 2; end++) ForEachAssetJoin(segment, end, d, look_at);
				});
			}

			/* A gap can only be closed if nothing else has to come along. Leaving one open can block another one. */
			for (bool changed = true; changed; ) {
				changed = false;
				std::unordered_set<uint64_t> going;
				for (const AssetGap &gap : gaps) going.insert(gap.segments.begin(), gap.segments.end());
				const size_t removed = std::erase_if(gaps, [&](const AssetGap &gap) {
					if (std::ranges::all_of(gap.tiles, [&](TileIndex tile) { return IsAssetTileCovered(tile, d, giver, going); })) return false;
					blocked++;
					left_over.insert(gap.piece.begin(), gap.piece.end());
					return true;
				});
				changed = removed != 0;
			}

			std::set<TileIndex> add;
			for (const AssetGap &gap : gaps) {
				if (selection.fill_gaps) {
					add.insert(gap.tiles.begin(), gap.tiles.end());
				} else {
					open_gaps++;
					left_over.insert(gap.piece.begin(), gap.piece.end());
				}
			}

			if (add.empty()) {
				plan.open_gaps += open_gaps;
				plan.dead_ends += dead_ends;
				plan.shared_sections += shared;
				plan.station_sections += stations;
				plan.kept_out_sections += kept_out;
				plan.blocked_sections += blocked;
				plan.left_over.insert(left_over.begin(), left_over.end());
				break;
			}
			for (TileIndex tile : add) {
				if (!plan.tiles.contains(tile)) plan.filled.insert(tile);
			}
			AddAssetTrack(plan, add, d);
		}

		/* Moving track which, together with the track of the receiver, leads to no station or depot. */
		const std::vector<TileIndex> moving = get_moving();
		std::unordered_set<uint64_t> visited;
		for (TileIndex from : moving) {
			ForEachAssetSegment(from, d, [&](const AssetSegment &start) {
				if (!visited.insert(start.Key()).second) return;
				std::vector<AssetSegment> todo{start};
				bool facility = false;
				while (!todo.empty()) {
					const AssetSegment segment = todo.back();
					todo.pop_back();
					if (moves(segment.tile)) {
						/* The station itself may stay when only the track below it moves. */
						if ((plan.tiles.at(segment.tile) & ASSET_PART_TILE) != 0 && HasAssetFacility(segment.tile, d, giver)) facility = true;
					} else if (HasAssetFacility(segment.tile, d, receiver)) {
						facility = true;
					}
					for (uint end = 0; end < 2; end++) {
						ForEachAssetJoin(segment, end, d, [&](const AssetSegment &next) {
							if (!moves(next.tile) && (!Company::IsValidID(receiver) || GetAssetTrackOwner(next.tile, d) != receiver)) return;
							if (visited.insert(next.Key()).second) todo.push_back(next);
						});
					}
				}
				if (!facility) plan.stray_sections++;
			});
		}
	}
}

/**
 * Find the track of a company which has no station or depot and which other companies are connected to in two places or
 * more: what was left behind, or what lies across their lines.
 * @param company The company.
 * @return The sections, railways first, in the order of the map.
 */
std::vector<AssetTrackSection> FindAssetSections(CompanyID company)
{
	std::vector<std::vector<TileIndex>> found(ASSET_MAP_PARTS);
	ForEachAssetMapPart([&](uint part, TileIndex begin, TileIndex end) {
		for (TileIndex tile = begin; tile < end; ++tile) {
			if (GetAssetTrackOwner(tile, AssetDepartment::Rail) == company || GetAssetTrackOwner(tile, AssetDepartment::Tram) == company) {
				found[part].push_back(tile);
			}
		}
	});

	std::vector<AssetTrackSection> result;
	for (AssetDepartment d : ASSET_TRACK_DEPARTMENTS) {
		std::unordered_set<uint64_t> visited;
		for (const std::vector<TileIndex> &part : found) {
			for (TileIndex tile : part) {
				if (GetAssetTrackOwner(tile, d) != company) continue;
				bool fresh = false;
				ForEachAssetSegment(tile, d, [&](const AssetSegment &segment) { fresh |= !visited.contains(segment.Key()); });
				if (!fresh) continue;
				const AssetWholeSection whole = CollectAssetSection(tile, d, company, visited);
				if (!whole.IsLeftOver()) continue;
				size_t most = 0;
				CompanyID neighbour{};
				for (const auto &[other, points] : whole.others) {
					if (points.size() > most) {
						most = points.size();
						neighbour = other;
					}
				}
				result.push_back({{d, tile}, static_cast<uint>(whole.tiles.size()), neighbour});
			}
		}
	}
	return result;
}

/* Planning: vehicles and groups. */

/** Vehicles of the giver and what happens to its groups. */
struct AssetVehicles {
	std::vector<Vehicle *> moved;    ///< Heads of the chains which move.
	std::vector<Vehicle *> retained; ///< Heads of the chains which stay.
};

/** Depth of a group below the top, with a limit so that damaged data cannot loop. */
static uint GetGroupDepth(const Group *g)
{
	uint depth = 0;
	while (depth < 1000) {
		g = Group::GetIfValid(g->parent);
		if (g == nullptr) break;
		depth++;
	}
	return depth;
}

/** Choose the vehicles and groups of the selection. */
static CommandCost PlanAssetVehicles(AssetTransferPlan &plan, AssetVehicles &vehicles, const AssetSelection &selection)
{
	const CompanyID giver = plan.giver;

	/* Groups which the selection names, with their subgroups, by department. */
	std::array<std::set<GroupID>, ASSET_VEHICLE_DEPARTMENTS> listed;
	for (size_t i = 0; i < ASSET_VEHICLE_DEPARTMENTS; i++) {
		const AssetVehicleSelection &chosen = selection.vehicles[i];
		if (chosen.mode == AssetSelectMode::None) continue;
		const VehicleType type = GetAssetDepartmentVehicleType(static_cast<AssetDepartment>(i));
		if (chosen.mode == AssetSelectMode::Some) {
			for (GroupID id : chosen.groups) {
				const Group *g = Group::GetIfValid(id);
				if (g == nullptr || g->owner != giver || g->vehicle_type != type) return CMD_ERROR;
			}
		}
		for (const Group *g : Group::Iterate()) {
			if (g->owner != giver || g->vehicle_type != type) continue;
			if (chosen.mode == AssetSelectMode::All ||
					std::ranges::any_of(chosen.groups, [&](GroupID id) { return GroupIsInGroup(g->index, id); })) {
				listed[i].insert(g->index);
			}
		}
	}

	/* Which groups have vehicles which move, and which have vehicles which stay, directly or in subgroups. */
	std::set<GroupID> with_moved, with_retained;
	for (Vehicle *v : Vehicle::Iterate()) {
		if (v->owner != giver || !IsAssetVehicleHead(v)) continue;
		const AssetDepartment d = GetAssetVehicleDepartment(v);
		const AssetVehicleSelection &chosen = selection.Vehicles(d);
		bool moves = chosen.mode == AssetSelectMode::All;
		if (chosen.mode == AssetSelectMode::Some) {
			moves = IsDefaultGroupID(v->group_id) ? chosen.ungrouped : listed[to_underlying(d)].contains(v->group_id);
		}
		(moves ? vehicles.moved : vehicles.retained).push_back(v);

		const Group *g = Group::GetIfValid(v->group_id);
		for (uint i = 0; g != nullptr && i < 1000; i++, g = Group::GetIfValid(g->parent)) {
			(moves ? with_moved : with_retained).insert(g->index);
		}
	}

	std::vector<const Group *> groups;
	for (const Group *g : Group::Iterate()) {
		if (g->owner == giver) groups.push_back(g);
	}
	std::ranges::stable_sort(groups, {}, [](const Group *g) { return GetGroupDepth(g); });

	for (const Group *g : groups) {
		bool is_listed = false;
		bool takes_empty = false; // Whether an empty group goes along.
		for (size_t i = 0; i < ASSET_VEHICLE_DEPARTMENTS; i++) {
			if (!listed[i].contains(g->index)) continue;
			is_listed = true;
			const AssetDepartment d = static_cast<AssetDepartment>(i);
			if (selection.Vehicles(d).mode == AssetSelectMode::Some || (d != AssetDepartment::Road && d != AssetDepartment::Tram)) takes_empty = true;
		}
		if (selection.Vehicles(AssetDepartment::Road).mode == AssetSelectMode::All && selection.Vehicles(AssetDepartment::Tram).mode == AssetSelectMode::All &&
				g->vehicle_type == VehicleType::Road) {
			takes_empty = true;
		}

		const bool moved = with_moved.contains(g->index);
		const bool retained = with_retained.contains(g->index);
		if (is_listed && !retained && (moved || takes_empty)) {
			plan.moved_groups.push_back(g->index);
		} else if (moved) {
			plan.copied_groups.push_back(g->index);
		}
	}

	for (const Vehicle *v : vehicles.moved) plan.vehicles.push_back(v->index);
	return CommandCost();
}

/* Planning: agreements. */

/** The plan as far as the permission of vehicles to use infrastructure looks at it. */
struct AssetAccess {
	const AssetTransferPlan &plan;
	std::set<StationID> moved_stations;

	AssetAccess(const AssetTransferPlan &plan) : plan(plan)
	{
		for (const AssetStation &st : plan.stations) {
			if (st.moves) this->moved_stations.insert(st.station);
		}
	}

	bool TileMoves(TileIndex tile) const
	{
		auto it = this->plan.tiles.find(tile);
		return it != this->plan.tiles.end() && (it->second & ASSET_PART_TILE) != 0;
	}

	CompanyID TileOwnerAfter(TileIndex tile) const
	{
		return this->TileMoves(tile) ? this->plan.receiver : GetTileOwner(tile);
	}

	CompanyID StationOwnerAfter(const BaseStation *st) const
	{
		return this->moved_stations.contains(st->index) ? this->plan.receiver : st->owner;
	}
};

/** Test whether a company may use property of another one now, without the setting which lets everybody. */
static bool HasAssetAccess(VehicleType type, CompanyID user, Owner owner)
{
	return owner == user || owner == OWNER_NONE || HasInfraAgreement(type, user, owner);
}

/** Vehicles of one company which all have the same owner after the transfer. */
struct AssetActor {
	CompanyID owner{};                    ///< Owner now.
	CompanyID new_owner{};                ///< Owner after the transfer.
	std::vector<const Vehicle *> vehicles; ///< Heads of the chains.
};

/**
 * Owners, after the transfer, of everything the vehicles of an actor use or can get to now.
 * @param access The plan.
 * @param actor The vehicles.
 * @param type Type of the vehicles to look at.
 * @return The owners which are companies.
 */
static std::set<CompanyID> GetUsedAssetOwners(const AssetAccess &access, const AssetActor &actor, VehicleType type)
{
	std::set<CompanyID> used;
	auto note = [&](Owner now, CompanyID after) {
		if (Company::IsValidID(now) && HasAssetAccess(type, actor.owner, now)) used.insert(after);
	};
	auto use_tile = [&](TileIndex tile) {
		note(GetTileOwner(tile), access.TileOwnerAfter(tile));
	};
	auto use_station = [&](StationID id) {
		const BaseStation *st = BaseStation::GetIfValid(id);
		if (st != nullptr && st->owner != OWNER_NONE) note(st->owner, access.StationOwnerAfter(st));
	};
	auto use_order = [&](const Vehicle *v, const Order &order) {
		switch (order.GetType()) {
			case OT_GOTO_STATION:
			case OT_GOTO_WAYPOINT:
			case OT_IMPLICIT:
				use_station(order.GetDestination().ToStationID());
				break;
			case OT_GOTO_DEPOT: {
				if ((order.GetDepotActionType() & ODATFB_NEAREST_DEPOT) != 0) break;
				if (type == VehicleType::Aircraft) {
					use_station(order.GetDestination().ToStationID());
				} else {
					const Depot *depot = Depot::GetIfValid(order.GetDestination().ToDepotID());
					if (depot != nullptr) use_tile(depot->xy);
				}
				break;
			}
			case OT_LOADING:
			case OT_LOADING_ADVANCE:
				use_station(v->last_station_visited);
				break;
			default:
				break;
		}
	};

	std::vector<TileIndex> rail_seeds;
	for (const Vehicle *v : actor.vehicles) {
		if (v->type != type) continue;
		if (v->IsPrimaryVehicle()) {
			for (const Order *order : v->Orders()) use_order(v, *order);
			use_order(v, v->current_order);
		}
		switch (type) {
			case VehicleType::Train:
				for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
					if (IsValidTile(u->tile)) rail_seeds.push_back(u->tile);
				}
				break;
			case VehicleType::Road:
				for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
					if (IsValidTile(u->tile) && (IsRoadDepotTile(u->tile) || IsBayRoadStopTile(u->tile))) use_tile(u->tile);
				}
				break;
			case VehicleType::Ship:
				if (IsValidTile(v->tile) && IsShipDepotTile(v->tile)) use_tile(v->tile);
				break;
			case VehicleType::Aircraft:
				use_station(Aircraft::From(v)->targetairport);
				break;
			default:
				break;
		}
	}

	/* A train uses whatever it can get to: an order to a station of its own company may lead over the track of another. */
	if (!rail_seeds.empty()) {
		std::vector<bool> visited(Map::Size(), false);
		std::vector<TileIndex> todo;
		auto visit = [&](TileIndex tile) {
			if (visited[tile.base()]) return;
			if (!IsValidTile(tile) || GetRailTrackdirs(tile) == TRACKDIR_BIT_NONE) return;
			if (!HasAssetAccess(type, actor.owner, GetTileOwner(tile))) return;
			visited[tile.base()] = true;
			todo.push_back(tile);
		};
		for (TileIndex tile : rail_seeds) visit(tile);
		while (!todo.empty()) {
			const TileIndex tile = todo.back();
			todo.pop_back();
			use_tile(tile);
			ForEachRailNeighbour(tile, visit);
		}
	}

	return used;
}

/** Add an agreement to those of the plan. */
static void AddPlannedAgreement(AssetTransferPlan &plan, CompanyID a, CompanyID b, VehicleType type)
{
	if (b < a) std::swap(a, b);
	for (AssetAgreement &existing : plan.agreements) {
		if (existing.first == a && existing.second == b) {
			SetBit(existing.types, to_underlying(type));
			return;
		}
	}
	AssetAgreement added{a, b, 0};
	SetBit(added.types, to_underlying(type));
	plan.agreements.push_back(added);
}

/** Test whether the plan or the existing agreements let two companies use each other's property after the transfer. */
static bool HasPlannedAgreement(const AssetTransferPlan &plan, VehicleType type, CompanyID a, CompanyID b)
{
	if (a == b || IsInfrastructureSharingEnabled(type) || HasInfraAgreement(type, a, b)) return true;
	if (b < a) std::swap(a, b);
	return std::ranges::any_of(plan.agreements, [&](const AssetAgreement &x) {
		return x.first == a && x.second == b && HasBit(x.types, to_underlying(type));
	});
}

/** Work out the agreements which keep every vehicle able to go where it went before. */
static CommandCost PlanAssetAgreements(AssetTransferPlan &plan, const AssetVehicles &vehicles)
{
	const CompanyID giver = plan.giver;
	const CompanyID receiver = plan.receiver;
	const bool receiver_exists = Company::IsValidID(receiver);
	const bool in_group = !receiver_exists || HasFullShareControl(giver, receiver);
	const AssetAccess access(plan);

	std::vector<AssetActor> actors;
	actors.push_back({giver, giver, {vehicles.retained.begin(), vehicles.retained.end()}});
	actors.push_back({giver, receiver, {vehicles.moved.begin(), vehicles.moved.end()}});

	/* The receiver and the companies which have agreements with the giver. */
	std::set<CompanyID> others;
	if (receiver_exists) others.insert(receiver);
	for (const InfraAgreement &a : _share_state.agreements) {
		if (a.first == giver) others.insert(a.second);
		if (a.second == giver) others.insert(a.first);
	}
	for (CompanyID company : others) {
		AssetActor actor{company, company, {}};
		for (const Vehicle *v : Vehicle::Iterate()) {
			if (v->owner == company && IsAssetVehicleHead(v)) actor.vehicles.push_back(v);
		}
		actors.push_back(std::move(actor));
	}

	/* Depots of the giver and whether they move, to see that nobody is left without one. */
	std::array<bool, ASSET_VEHICLE_DEPARTMENTS> depot_moves{}, depot_stays{};
	const AssetAccess &a = access;
	for (const Depot *depot : Depot::Iterate()) {
		if (!IsValidTile(depot->xy) || !IsDepotTile(depot->xy) || GetTileOwner(depot->xy) != giver) continue;
		AssetDepartment d;
		switch (GetDepotVehicleType(depot->xy)) {
			case VehicleType::Road: d = GetRoadStructureDepartment(depot->xy); break;
			case VehicleType::Ship: d = AssetDepartment::Water; break;
			default: continue; // Trains are covered by the track they can get to.
		}
		(a.TileMoves(depot->xy) ? depot_moves : depot_stays)[to_underlying(d)] = true;
	}
	for (const Station *st : Station::Iterate()) {
		if (st->owner != giver || !st->facilities.Test(StationFacility::Airport) || !st->airport.HasHangar()) continue;
		(a.moved_stations.contains(st->index) ? depot_moves : depot_stays)[to_underlying(AssetDepartment::Air)] = true;
	}

	for (size_t actor_index = 0; actor_index < actors.size(); actor_index++) {
		const AssetActor &actor = actors[actor_index];
		if (actor.vehicles.empty()) continue;
		for (VehicleType type : {VehicleType::Train, VehicleType::Road, VehicleType::Ship, VehicleType::Aircraft}) {
			std::set<CompanyID> used = GetUsedAssetOwners(access, actor, type);

			/* The retained and the moved vehicles of the giver need a depot on their side or permission for the other. */
			if (actor_index < 2 && type != VehicleType::Train) {
				for (const Vehicle *v : actor.vehicles) {
					if (v->type != type) continue;
					const size_t d = to_underlying(GetAssetVehicleDepartment(v));
					if (actor_index == 0 && !depot_stays[d] && depot_moves[d]) used.insert(receiver);
					if (actor_index == 1 && !depot_moves[d] && depot_stays[d]) used.insert(giver);
				}
			}

			for (CompanyID owner : used) {
				if (owner == actor.new_owner) continue;
				if (owner != ASSET_NEW_COMPANY && !Company::IsValidID(owner)) continue;
				const CompanyID user = actor.new_owner;
				if (user != ASSET_NEW_COMPANY && owner != ASSET_NEW_COMPANY && HasInfraAgreement(type, user, owner)) continue;

				const bool between = (user == giver && owner == receiver) || (user == receiver && owner == giver);
				const bool third_party = !between && user != giver && user != receiver;
				const bool moved_on_third = actor_index == 1 && owner != giver;
				if (moved_on_third) {
					/* A vehicle which moves used the property of a third company by an agreement of the giver. */
					if (IsInfrastructureSharingEnabled(type)) continue;
					if (!in_group) return CommandCost(STR_ERROR_ASSET_THIRD_PARTY);
				} else if (third_party) {
					/* A company with an agreement with the giver keeps access to what moves. */
					if (owner != receiver) continue;
				} else if (!between && !(user == receiver && owner == giver)) {
					continue;
				}
				AddPlannedAgreement(plan, user, owner, type);
			}
		}
	}
	return CommandCost();
}

/**
 * Test whether there are trains in the track around a tile, as far as signals and depots, without crossing to track
 * which is closed to the company owning the tile.
 */
static bool HasTrainsInBlock(TileIndex start, CompanyID owner)
{
	std::set<TileIndex> visited{start};
	std::vector<TileIndex> todo{start};
	while (!todo.empty()) {
		const TileIndex tile = todo.back();
		todo.pop_back();
		if (HasVehicleOnTile<VehicleType::Train>(tile, [](const Train *) { return true; })) return true;
		if (tile != start && ((IsTileType(tile, TileType::Railway) && IsPlainRail(tile) && HasSignals(tile)) || IsRailDepotTile(tile))) continue;
		ForEachRailNeighbour(tile, [&](TileIndex next) {
			if (!HasAssetAccess(VehicleType::Train, owner, GetTileOwner(next))) return;
			if (visited.insert(next).second) todo.push_back(next);
		});
	}
	return false;
}

/**
 * Refuse a transfer which would leave a signal program looking at the signal of another company, which signals do not
 * allow for.
 */
static CommandCost CheckAssetSignalLinks(AssetTransferPlan &plan)
{
	const AssetAccess access(plan);
	bool split = false;
	ForEachSignalDependency([&](const SignalReference &on, const SignalReference &dependant) {
		if (access.TileOwnerAfter(on.tile) == access.TileOwnerAfter(dependant.tile)) return;
		plan.left_over.insert(on.tile);
		plan.left_over.insert(dependant.tile);
		split = true;
	});
	return split ? CommandCost(STR_ERROR_ASSET_SIGNAL_LINKS) : CommandCost();
}

/**
 * Refuse a transfer which joins track that was closed to each other while there are trains on both sides: they could
 * meet head on.
 */
static CommandCost CheckAssetTrainCollisions(const AssetTransferPlan &plan)
{
	if (!Company::IsValidID(plan.receiver) || IsInfrastructureSharingEnabled(VehicleType::Train)) return CommandCost();
	const AssetAccess access(plan);

	for (const auto &[tile, parts] : plan.tiles) {
		if ((parts & ASSET_PART_TILE) == 0 || GetRailTrackdirs(tile) == TRACKDIR_BIT_NONE) continue;
		bool unsafe = false;
		ForEachRailNeighbour(tile, [&](TileIndex next) {
			if (unsafe || access.TileMoves(next)) return;
			const Owner other = GetTileOwner(next);
			if (HasAssetAccess(VehicleType::Train, plan.giver, other)) return;
			if (!Company::IsValidID(other) || !HasPlannedAgreement(plan, VehicleType::Train, plan.receiver, other)) return;
			if (HasTrainsInBlock(tile, plan.giver) && HasTrainsInBlock(next, other)) unsafe = true;
		});
		if (unsafe) return CommandCost(STR_ERROR_ASSET_TRAINS_COULD_COLLIDE);
	}

	/* A new agreement also opens every other place where the tracks of the two companies meet. */
	std::set<CompanyID> companies;
	for (const AssetAgreement &a : plan.agreements) {
		if (!HasBit(a.types, to_underlying(VehicleType::Train))) continue;
		companies.insert(a.first);
		companies.insert(a.second);
	}
	if (companies.empty()) return CommandCost();

	std::vector<std::vector<std::pair<TileIndex, TileIndex>>> found(ASSET_MAP_PARTS);
	ForEachAssetMapPart([&](uint part, TileIndex begin, TileIndex end) {
		for (TileIndex tile = begin; tile < end; ++tile) {
			if (!MayHaveAssetTrack(tile) || GetRailTrackdirs(tile) == TRACKDIR_BIT_NONE || access.TileMoves(tile)) continue;
			const Owner owner = GetTileOwner(tile);
			if (!companies.contains(owner)) continue;
			ForEachRailNeighbour(tile, [&](TileIndex next) {
				if (access.TileMoves(next)) return;
				const Owner other = GetTileOwner(next);
				if (!Company::IsValidID(other) || HasAssetAccess(VehicleType::Train, owner, other)) return;
				if (HasPlannedAgreement(plan, VehicleType::Train, owner, other)) found[part].emplace_back(tile, next);
			});
		}
	});
	for (const auto &part : found) {
		for (const auto &[tile, next] : part) {
			if (HasTrainsInBlock(tile, GetTileOwner(tile)) && HasTrainsInBlock(next, GetTileOwner(next))) {
				return CommandCost(STR_ERROR_ASSET_TRAINS_COULD_COLLIDE);
			}
		}
	}
	return CommandCost();
}

/* Planning: money, limits and the whole. */

/** Price of building a whole bridge or tunnel, without the road on it. */
static Money GetTunnelBridgeBuildValue(TileIndex tile)
{
	const TileIndex other = GetOtherTunnelBridgeEnd(tile);
	const int length = static_cast<int>(GetTunnelBridgeLength(tile, other)) + 2;
	const TransportType transport = GetTunnelBridgeTransportType(tile);

	Money value = 0;
	if (transport == TransportType::Rail) value += RailBuildCost(GetRailType(tile)) * length;
	if (IsTunnel(tile)) {
		value += _price[Price::BuildTunnel] * length;
	} else if (transport == TransportType::Water) {
		value += _price[Price::BuildAqueduct] * CalcBridgeLenCostFactor(length);
	} else {
		value += Money{static_cast<int64_t>(_price[Price::BuildBridge]) * CalcBridgeLenCostFactor(length) * GetBridgeSpec(GetBridgeType(tile))->price >> 8};
	}
	if (IsTunnelBridgeWithSignalSimulation(tile)) {
		value += _price[Price::BuildSignals] * static_cast<int>(GetTunnelBridgeSignalSimulationSignalCount(tile, other));
	}
	return value;
}

/** Price of building the part of a station on a tile, without the road on it. */
static Money GetStationTileBuildValue(TileIndex tile)
{
	switch (GetStationType(tile)) {
		/* The price of the length of a platform is paid once for all its tracks, and left out. */
		case StationType::Rail: return _price[Price::BuildStationRail] + RailBuildCost(GetRailType(tile));
		case StationType::RailWaypoint: return _price[Price::BuildWaypointRail] + RailBuildCost(GetRailType(tile));
		case StationType::Airport: return _price[Price::BuildStationAirport];
		/* A dock has two tiles and is paid for once. */
		case StationType::Dock: return GetStationGfx(tile) < GFX_DOCK_BASE_WATER_PART ? _price[Price::BuildStationDock] : Money{0};
		/* A buoy is for everyone and has no owner of its own; only the canal below it has. */
		case StationType::Bus:
		case StationType::Truck:
		case StationType::RoadWaypoint: {
			const Price category = IsBusStop(tile) ? Price::BuildStationBus : Price::BuildStationTruck;
			const RoadStopSpec *spec = GetRoadStopSpec(tile);
			return spec != nullptr ? spec->GetBuildCost(category) : _price[category];
		}
		default: return 0;
	}
}

/**
 * What it would cost now to build the parts of a tile: the worth of property both when it is moved to another company and
 * in the price of a share. Nothing counts for more than what had to be paid to build it, so that building cannot raise
 * the price of a share.
 * @param tile The tile.
 * @param parts Which parts of it, see #ASSET_PART_TILE.
 * @return The price, not negative.
 */
Money GetAssetTileValue(TileIndex tile, uint8_t parts)
{
	Money value = 0;
	const TileType type = GetTileType(tile);

	/* Road and tram, which each may have an owner of their own. */
	for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
		if ((parts & (rtt == RoadTramType::Tram ? ASSET_PART_TRAM : ASSET_PART_ROAD)) == 0 || !MayHaveRoad(tile) || !HasTileRoadType(tile, rtt)) continue;
		/* The price of a road depot includes its road. */
		if (type == TileType::Road && IsRoadDepot(tile)) continue;
		int pieces = 2;
		if (type == TileType::Road && IsNormalRoad(tile)) pieces = CountBits(GetRoadBits(tile, rtt));
		/* Each end of a bridge or tunnel counts half of the two road pieces of every tile. */
		if (type == TileType::TunnelBridge) pieces = static_cast<int>(GetTunnelBridgeLength(tile, GetOtherTunnelBridgeEnd(tile))) + 2;
		value += RoadBuildCost(GetRoadType(tile, rtt)) * pieces;
	}

	if ((parts & ASSET_PART_TILE) == 0) return std::max<Money>(value, 0);

	switch (type) {
		case TileType::Railway:
			if (IsRailDepot(tile)) {
				value += _price[Price::BuildDepotTrain] + RailBuildCost(GetRailType(tile));
			} else {
				for (Track track : SetTrackBitIterator(GetTrackBits(tile))) value += RailBuildCost(GetRailTypeByTrack(tile, track));
				/* A track is paid once for its signals, whether they face one way or both. */
				for (Track track : SetTrackBitIterator(GetTrackBits(tile))) {
					if (HasSignalOnTrack(tile, track)) value += _price[Price::BuildSignals];
				}
			}
			break;

		case TileType::Road:
			if (IsRoadDepot(tile)) value += _price[Price::BuildDepotRoad];
			if (IsLevelCrossing(tile)) value += RailBuildCost(GetRailType(tile));
			break;

		case TileType::Station:
			value += GetStationTileBuildValue(tile);
			break;

		case TileType::TunnelBridge:
			value += GetTunnelBridgeBuildValue(tile) / 2;
			break;

		case TileType::Water:
			if (IsShipDepot(tile)) {
				value += _price[Price::BuildDepotShip] / 2;
			} else if (IsLock(tile)) {
				value += _price[Price::BuildLock] / 3;
			}
			break;

		case TileType::Object: {
			const ObjectType object = GetObjectType(tile);
			if (object == OBJECT_OWNED_LAND || object >= NEW_OBJECT_OFFSET) value += ObjectSpec::GetByTile(tile)->GetBuildCost();
			break;
		}

		default:
			break;
	}

	/* A canal below anything else was built as well. The ends of a lock come with the lock. */
	if (type != TileType::TunnelBridge && !(type == TileType::Water && IsLock(tile)) &&
			HasTileWaterClass(tile) && GetWaterClass(tile) == WaterClass::Canal) {
		value += _price[Price::BuildCanal];
	}
	return std::max<Money>(value, 0);
}

/**
 * Go through the whole map in #ASSET_MAP_PARTS parts of consecutive tiles, on several threads as large maps take long.
 * The map must not change meanwhile; reading it is all the work may do. Results which are put together in the order of
 * the parts do not depend on the number of threads.
 * @param work Called once for each part with its number and its tiles from \a begin up to but without \a end.
 */
void ForEachAssetMapPart(const std::function<void(uint part, TileIndex begin, TileIndex end)> &work)
{
	std::atomic<uint> next{0};
	auto run = [&]() {
		const uint64_t size = Map::Size();
		for (uint part = next++; part < ASSET_MAP_PARTS; part = next++) {
			work(part, TileIndex(static_cast<uint32_t>(size * part / ASSET_MAP_PARTS)),
					TileIndex(static_cast<uint32_t>(size * (part + 1) / ASSET_MAP_PARTS)));
		}
	};

	/* Small maps are done before the threads would have started. */
	std::array<std::thread, 15> threads;
	const size_t helpers = Map::Size() < (1U << 20) ? 0 : std::min<size_t>(std::max(std::thread::hardware_concurrency(), 1U) - 1, threads.size());
	for (size_t i = 0; i < helpers; i++) {
		if (!StartNewThread(&threads[i], "ottd:assets", [&run]() { run(); })) break;
	}
	run();
	for (std::thread &thread : threads) {
		if (thread.joinable()) thread.join();
	}
}

/** Add the property on the tiles from \a begin up to \a end, see #AddAssetPropertyValues. */
static void AddAssetPropertyValuesOfTiles(std::span<Money> values, TileIndex begin, TileIndex end)
{
	auto add = [&](Owner owner, TileIndex tile, uint8_t parts) {
		if (owner.base() < values.size() && Company::IsValidID(owner)) values[owner.base()] += GetAssetTileValue(tile, parts);
	};

	for (TileIndex tile = begin; tile < end; ++tile) {
		const TileType type = GetTileType(tile);
		if (type != TileType::Railway && type != TileType::Road && type != TileType::Station &&
				type != TileType::TunnelBridge && type != TileType::Water && type != TileType::Object) {
			continue;
		}

		/* Other kinds of tiles keep other things where a road keeps its type. */
		for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
			if (!MayHaveRoad(tile) || !HasTileRoadType(tile, rtt)) continue;
			add(GetRoadOwner(tile, rtt), tile, rtt == RoadTramType::Tram ? ASSET_PART_TRAM : ASSET_PART_ROAD);
		}
		add(GetTileOwner(tile), tile, ASSET_PART_TILE);
	}
}

/**
 * Add what building the property of each company would cost now, see #GetAssetTileValue. This goes through the whole map.
 * @param values Values of the companies, by their number.
 */
void AddAssetPropertyValues(std::span<Money> values)
{
	std::vector<std::vector<Money>> sums(ASSET_MAP_PARTS, std::vector<Money>(values.size()));
	ForEachAssetMapPart([&](uint part, TileIndex begin, TileIndex end) {
		AddAssetPropertyValuesOfTiles(sums[part], begin, end);
	});
	for (const std::vector<Money> &sum : sums) {
		for (size_t i = 0; i < values.size(); i++) values[i] += sum[i];
	}
}

/** What removing the track on a tile gives back. */
static Money GetRailRemovalValue(TileIndex tile)
{
	RailType rt;
	uint pieces = 1;
	switch (GetTileType(tile)) {
		case TileType::Railway:
			if (IsPlainRail(tile)) {
				Money value = 0;
				for (Track track : SetTrackBitIterator(GetTrackBits(tile))) value += std::max<Money>(-RailClearCost(GetRailTypeByTrack(tile, track)), 0);
				return value;
			}
			rt = GetRailType(tile);
			break;
		case TileType::Road:
			if (!IsLevelCrossing(tile)) return 0;
			rt = GetRailType(tile);
			break;
		case TileType::Station:
			if (!HasStationRail(tile)) return 0;
			rt = GetRailType(tile);
			break;
		case TileType::TunnelBridge:
			if (GetTunnelBridgeTransportType(tile) != TransportType::Rail) return 0;
			rt = GetRailType(tile);
			pieces = (GetTunnelBridgeLength(tile, GetOtherTunnelBridgeEnd(tile)) / 2) + 1;
			break;
		default:
			return 0;
	}
	return std::max<Money>(-RailClearCost(rt), 0) * pieces;
}

static void AddAssetHash(uint64_t &hash, uint64_t value)
{
	for (uint i = 0; i < 8; i++) {
		hash ^= (value >> (i * 8)) & 0xFF;
		hash *= 0x100000001B3ULL;
	}
}

/**
 * A number which changes when something is taken out of what a plan moves, or is changed. An offer keeps it, so that
 * what the buyer accepts is what the seller offered.
 */
static uint64_t GetAssetSignature(const AssetTransferPlan &plan)
{
	uint64_t hash = 0xCBF29CE484222325ULL;
	for (const auto &[tile, parts] : plan.tiles) {
		AddAssetHash(hash, tile.base());
		AddAssetHash(hash, parts);
		AddAssetHash(hash, to_underlying(GetTileType(tile)));
		const TrackdirBits trackdirs = GetRailTrackdirs(tile);
		if (trackdirs != TRACKDIR_BIT_NONE) {
			const TrackBits tracks = TrackdirBitsToTrackBits(trackdirs);
			AddAssetHash(hash, static_cast<uint64_t>(tracks));
			for (Track track : SetTrackBitIterator(tracks)) AddAssetHash(hash, static_cast<uint64_t>(GetRailTypeByTrack(tile, track)));
		}
		if (MayHaveRoad(tile)) {
			for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
				if (!HasTileRoadType(tile, rtt)) continue;
				AddAssetHash(hash, static_cast<uint64_t>(GetRoadType(tile, rtt)));
				AddAssetHash(hash, GetAnyRoadBits(tile, rtt).base());
			}
		}
		if (IsTileType(tile, TileType::Railway)) {
			AddAssetHash(hash, GetRailType(tile));
			if (IsPlainRail(tile)) AddAssetHash(hash, GetTrackBits(tile));
			if (IsPlainRail(tile) && HasSignals(tile)) AddAssetHash(hash, GetPresentSignals(tile));
		}
	}
	for (const AssetStation &st : plan.stations) {
		if (st.moves) AddAssetHash(hash, st.station.base());
	}
	std::vector<uint64_t> engines;
	for (VehicleID id : plan.vehicles) {
		for (const Vehicle *u = Vehicle::Get(id); u != nullptr; u = u->Next()) engines.push_back(u->engine_type.base());
	}
	std::ranges::sort(engines);
	for (uint64_t engine : engines) AddAssetHash(hash, engine);
	for (GroupID group : plan.moved_groups) AddAssetHash(hash, group.base());
	for (GroupID group : plan.copied_groups) AddAssetHash(hash, group.base());
	return hash;
}

/** Test that the receiver has room for the vehicles, and that the pools have room for the copies. */
static CommandCost CheckAssetLimits(const AssetTransferPlan &plan, const AssetVehicles &vehicles)
{
	std::array<uint, 4> count{};
	for (const Vehicle *v : vehicles.moved) {
		if (v->IsPrimaryVehicle()) count[to_underlying(v->type)]++;
	}
	if (Company::IsValidID(plan.receiver)) {
		for (const Vehicle *v : Vehicle::Iterate()) {
			if (v->owner == plan.receiver && IsAssetVehicleHead(v) && v->IsPrimaryVehicle()) count[to_underlying(v->type)]++;
		}
	}
	const std::array<uint, 4> limit{_settings_game.vehicle.max_trains, _settings_game.vehicle.max_roadveh, _settings_game.vehicle.max_ships, _settings_game.vehicle.max_aircraft};
	for (size_t i = 0; i < count.size(); i++) {
		bool moves_type = std::ranges::any_of(vehicles.moved, [&](const Vehicle *v) { return to_underlying(v->type) == i; });
		if (moves_type && count[i] > limit[i]) return CommandCost(STR_ERROR_ASSET_TOO_MANY_VEHICLES);
	}

	if (!plan.copied_groups.empty() && !Group::CanAllocateItem(plan.copied_groups.size())) return CommandCost(STR_ERROR_ASSET_TOO_MANY_VEHICLES);

	std::set<const OrderList *> moved_lists, split;
	for (const Vehicle *v : vehicles.moved) {
		if (v->orders != nullptr) moved_lists.insert(v->orders);
	}
	for (const Vehicle *v : vehicles.retained) {
		if (v->orders != nullptr && moved_lists.contains(v->orders)) split.insert(v->orders);
	}
	if (!split.empty() && !OrderList::CanAllocateItem(split.size())) return CommandCost(STR_ERROR_NO_MORE_SPACE_FOR_ORDERS);
	return CommandCost();
}

/** Test the money of both sides. */
static CommandCost CheckAssetMoney(AssetTransferPlan &plan, const AssetVehicles &vehicles, Money amount)
{
	const Company *giver = Company::Get(plan.giver);
	const bool spinoff = !Company::IsValidID(plan.receiver);
	const Money price = spinoff ? Money{0} : amount;
	const Money capital = spinoff ? amount : Money{0};
	const Money debt = plan.debt;
	plan.price = price;
	plan.capital = capital;

	Money giver_profit = 0;
	Money remaining_value = 0;
	auto yearly_profit = [](const Vehicle *v) {
		return std::max<Money>(std::max<Money>(v->GetDisplayProfitLastYear(), v->GetDisplayProfitThisYear()), 0);
	};
	for (const Vehicle *v : vehicles.moved) {
		for (const Vehicle *u = v; u != nullptr; u = u->Next()) plan.vehicle_value += u->value;
		if (v->IsPrimaryVehicle()) plan.yearly_profit += yearly_profit(v);
	}
	for (const Vehicle *v : vehicles.retained) {
		for (const Vehicle *u = v; u != nullptr; u = u->Next()) remaining_value += u->value;
		if (v->IsPrimaryVehicle()) giver_profit += yearly_profit(v);
	}
	giver_profit += plan.yearly_profit;
	Money rail_refund = 0;
	for (const auto &[tile, parts] : plan.tiles) {
		plan.infrastructure_value += GetAssetTileValue(tile, parts);
		if ((parts & ASSET_PART_TILE) != 0) rail_refund += GetRailRemovalValue(tile);
	}
	plan.value = GetShareAssetValue(plan.yearly_profit, plan.vehicle_value + plan.infrastructure_value);
	plan.profit_share = giver_profit <= 0 ? 0 : static_cast<uint32_t>(MulDivShares(static_cast<int64_t>(plan.yearly_profit), 1000, static_cast<int64_t>(giver_profit), false));

	/* Loans are moved in the steps in which they are taken, and only those which the giver has. */
	if (debt < 0 || debt > giver->current_loan || debt % LOAN_INTERVAL != 0) return CommandCost(STR_ERROR_ASSET_DEBT);

	/* The money of the giver once the loan it passes on is off. */
	const Money cash = giver->money - GetShareUnpaidDividends(giver);
	const Money funds = cash - giver->current_loan + debt;

	/* A receiver may not get more loan than it has in money, vehicles and track which can be given back. */
	auto check_debt = [&](Money loan, Money max_loan, Money money) -> CommandCost {
		if (debt == 0) return CommandCost();
		if (loan + debt > max_loan) return CommandCost(STR_ERROR_ASSET_DEBT_LIMIT);
		if (loan + debt > money + plan.vehicle_value + rail_refund) return CommandCost(STR_ERROR_ASSET_RECEIVER_IN_DEBT);
		return CommandCost();
	};

	if (spinoff) {
		if (capital <= 0 || capital > std::min(cash, funds)) return CommandCost(STR_ERROR_SHARES_OWN_FUNDS);
		const CommandCost ret = check_debt(0, _economy.max_loan, capital);
		if (ret.Failed()) return ret;
	} else {
		/* What moves for more or less than it is worth moves money, of which the stock market has its part. A loan which
		 * goes along makes the property worth that much less. */
		const uint32_t giver_claim = GetShareMarketClaim(plan.giver);
		const uint32_t receiver_claim = GetShareMarketClaim(plan.receiver);
		const std::optional<Money> of_giver = GetShareMarketPayment(plan.value - debt - price, giver_claim, receiver_claim);
		const std::optional<Money> of_receiver = GetShareMarketPayment(price + debt - plan.value, receiver_claim, giver_claim);
		if (!of_giver.has_value() || !of_receiver.has_value()) return CommandCost(STR_ERROR_SHARES_MARKET_PART);
		plan.giver_payment = *of_giver;
		plan.receiver_payment = *of_receiver;
		if (price + plan.receiver_payment > 0 && GetShareFunds(plan.receiver) < price + plan.receiver_payment) return CommandCost(STR_ERROR_ASSET_BUYER_FUNDS);
		if (std::min(cash, std::max<Money>(funds, 0)) + price < plan.giver_payment) return CommandCost(STR_ERROR_SHARES_MARKET_PART);
		const Company *receiver = Company::Get(plan.receiver);
		const CommandCost ret = check_debt(receiver->current_loan, receiver->GetMaxLoan(), receiver->money - price - plan.receiver_payment);
		if (ret.Failed()) return ret;
	}

	/* What is bought with borrowed money may not leave: the company could then go bankrupt and keep the property. This
	 * test counts what removing track gives back, not what building the property would cost. */
	if (price + debt < GetShareAssetValue(plan.yearly_profit, plan.vehicle_value + rail_refund) + capital) {
		/* Track which stays counts as it does in the value of what leaves. */
		std::vector<Money> staying(ASSET_MAP_PARTS);
		ForEachAssetMapPart([&](uint part, TileIndex begin, TileIndex end) {
			Money sum = 0;
			for (TileIndex tile = begin; tile < end; ++tile) {
				const Money rail = GetRailRemovalValue(tile);
				if (rail == 0 || !IsTileOwner(tile, plan.giver)) continue;
				auto it = plan.tiles.find(tile);
				if (it == plan.tiles.end() || (it->second & ASSET_PART_TILE) == 0) sum += rail;
			}
			staying[part] = sum;
		});
		for (const Money &sum : staying) remaining_value += sum;
		const Money net = funds + price - plan.giver_payment - capital + remaining_value;
		if (net < 0) return CommandCost(STR_ERROR_ASSET_IN_DEBT);
	}
	return CommandCost();
}

/** #PlanAssetTransfer, giving the vehicles as well. */
static CommandCost PlanAsset(AssetTransferPlan &plan, AssetVehicles &vehicles, CompanyID giver, CompanyID receiver, Money amount, const AssetSelection &selection, Money debt)
{
	plan = {};
	plan.giver = giver;
	plan.receiver = receiver;
	plan.debt = debt;
	if (!_settings_game.economy.allow_shares || !Company::IsValidID(giver) || giver == receiver) return CMD_ERROR;
	if (receiver != ASSET_NEW_COMPANY && !Company::IsValidID(receiver)) return CMD_ERROR;
	if (amount < 0) return CMD_ERROR;

	/* The lists are worked out first, so that they can be shown even when the transfer is refused. */
	PlanAssetTiles(plan, selection);
	PlanAssetTrack(plan, selection);
	CommandCost ret = PlanAssetVehicles(plan, vehicles, selection);
	if (ret.Failed()) return ret;
	if (plan.stale_sections != 0) return CommandCost(STR_ERROR_ASSET_SECTION_CHANGED);
	if (plan.IsEmpty()) return CommandCost(STR_ERROR_ASSET_NOTHING_SELECTED);
	plan.signature = GetAssetSignature(plan);

	ret = PlanAssetAgreements(plan, vehicles);
	if (ret.Failed()) return ret;

	if (!CanPayOutShareFunds(giver)) return CommandCost(STR_ERROR_ASSET_OTHER_SHAREHOLDERS);
	if (receiver == ASSET_NEW_COMPANY) {
		if (!Company::CanAllocateItem()) return CommandCost(STR_ERROR_SHARES_TOO_MANY_COMPANIES);
	} else {
		if (amount > 0 && !CanPayOutShareFunds(receiver)) return CommandCost(STR_ERROR_ASSET_OTHER_SHAREHOLDERS);
		/* As with shares, the setting against giving money also stops handing property to strangers. */
		if (!_settings_game.economy.give_money && !HasFullShareControl(giver, receiver)) return CommandCost(STR_ERROR_SHARES_NO_DIRECT_TRADE);
	}

	ret = CheckAssetLimits(plan, vehicles);
	if (ret.Failed()) return ret;
	ret = CheckAssetTrainCollisions(plan);
	if (ret.Failed()) return ret;
	ret = CheckAssetSignalLinks(plan);
	if (ret.Failed()) return ret;
	return CheckAssetMoney(plan, vehicles, amount);
}

/**
 * Work out what a transfer would do, without doing it.
 * @param[out] plan What moves. Filled as far as possible also when the transfer is refused.
 * @param giver Company which gives the property.
 * @param receiver Company which gets it, or #ASSET_NEW_COMPANY for a new subsidiary.
 * @param amount Price, or the capital of a new subsidiary.
 * @param selection What is to be moved.
 * @param debt Loan of the giver which the receiver takes over.
 * @return Why the transfer is refused, or success.
 */
CommandCost PlanAssetTransfer(AssetTransferPlan &plan, CompanyID giver, CompanyID receiver, Money amount, const AssetSelection &selection, Money debt)
{
	AssetVehicles vehicles;
	return PlanAsset(plan, vehicles, giver, receiver, amount, selection, debt);
}

/* Doing it. */

/** Give the vehicles which move and which shared orders with vehicles which stay a list of their own. */
static void SplitAssetOrders(const AssetVehicles &vehicles)
{
	/* By index, not by address: the new lists get their numbers in this order, which all players must agree on. */
	std::map<OrderListID, std::vector<Vehicle *>> moved;
	for (Vehicle *v : vehicles.moved) {
		if (v->orders != nullptr) moved[v->orders->index].push_back(v);
	}
	std::set<OrderListID> stays;
	for (const Vehicle *v : vehicles.retained) {
		if (v->orders != nullptr && moved.contains(v->orders->index)) stays.insert(v->orders->index);
	}

	for (auto &[id, members] : moved) {
		if (!stays.contains(id)) continue;
		const OrderList *list = members.front()->orders;
		std::vector<Order> orders;
		for (const Order *order : list->Orders()) orders.push_back(*order);
		const std::vector<DispatchSchedule> schedules = const_cast<OrderList *>(list)->GetScheduledDispatchScheduleSet();
		const auto colour = list->GetRouteOverlayColour();

		for (Vehicle *v : members) {
			v->RemoveFromShared();
			v->orders = nullptr;
		}

		Vehicle *first = members.front();
		first->orders = OrderList::Create(std::move(orders), first);
		first->orders->GetScheduledDispatchScheduleSet() = schedules;
		first->orders->SetRouteOverlayColour(colour);
		for (size_t i = 1; i < members.size(); i++) {
			members[i]->orders = first->orders;
			members[i]->AddToShared(first);
		}
	}
}

/** Move the road and tram parts of a tile, and on road tiles the rail of a crossing. Not for bridges and tunnels. */
static void TransferRoadTile(TileIndex tile, uint8_t parts, CompanyID giver, CompanyID receiver)
{
	Company *from = Company::Get(giver);
	Company *to = Company::Get(receiver);
	const bool road_tile = IsTileType(tile, TileType::Road);

	if (road_tile && IsRoadDepot(tile)) {
		if ((parts & ASSET_PART_TILE) == 0 || !IsTileOwner(tile, giver)) return;
		RoadType rt = GetRoadTypeRoad(tile);
		if (rt == INVALID_ROADTYPE) rt = GetRoadTypeTram(tile);
		from->infrastructure.road[rt] -= 2;
		to->infrastructure.road[rt] += 2;
		SetTileOwner(tile, receiver);
		for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
			if (GetRoadOwner(tile, rtt) == giver) SetRoadOwner(tile, rtt, receiver);
		}
		return;
	}

	const bool crossing = road_tile && IsLevelCrossing(tile);
	for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
		if ((parts & (rtt == RoadTramType::Tram ? ASSET_PART_TRAM : ASSET_PART_ROAD)) == 0) continue;
		if (GetRoadOwner(tile, rtt) != giver) continue;
		const RoadType rt = GetRoadType(tile, rtt);
		if (rt != INVALID_ROADTYPE) {
			/* A level crossing and a road stop have two road bits. */
			const uint bits = (!road_tile || crossing) ? 2 : CountBits(GetRoadBits(tile, rtt));
			from->infrastructure.road[rt] -= bits;
			to->infrastructure.road[rt] += bits;
		}
		SetRoadOwner(tile, rtt, receiver);
	}

	if (crossing && (parts & ASSET_PART_TILE) != 0 && IsTileOwner(tile, giver)) {
		from->infrastructure.rail[GetRailType(tile)] -= LEVELCROSSING_TRACKBIT_FACTOR;
		to->infrastructure.rail[GetRailType(tile)] += LEVELCROSSING_TRACKBIT_FACTOR;
		SetTileOwner(tile, receiver);
	}
}

/** Move the tiles of the plan. */
static void TransferAssetTiles(const AssetTransferPlan &plan, CompanyID receiver)
{
	const CompanyID giver = plan.giver;
	std::set<TileIndex> road_structures;

	for (const auto &[tile, parts] : plan.tiles) {
		switch (GetTileType(tile)) {
			case TileType::Road:
				TransferRoadTile(tile, parts, giver, receiver);
				break;

			case TileType::Station:
				if (IsDriveThroughStopTile(tile)) {
					/* ChangeTileOwner would also hand over every road owned by the giver. */
					TransferRoadTile(tile, parts, giver, receiver);
					if ((parts & ASSET_PART_TILE) != 0) {
						Company::Get(giver)->infrastructure.station--;
						Company::Get(receiver)->infrastructure.station++;
						SetTileOwner(tile, receiver);
					}
				} else {
					ChangeTileOwner(tile, giver, receiver);
				}
				break;

			case TileType::TunnelBridge:
				if (GetTunnelBridgeTransportType(tile) == TransportType::Road) {
					road_structures.insert(std::min(tile, GetOtherTunnelBridgeEnd(tile)));
				} else {
					ChangeTileOwner(tile, giver, receiver);
				}
				break;

			default:
				ChangeTileOwner(tile, giver, receiver);
				break;
		}
	}

	for (TileIndex tile : road_structures) {
		const TileIndex other = GetOtherTunnelBridgeEnd(tile);
		SubtractRoadTunnelBridgeInfrastructure(tile, other);
		for (TileIndex end : {tile, other}) {
			auto it = plan.tiles.find(end);
			if (it == plan.tiles.end()) continue;
			for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
				if ((it->second & (rtt == RoadTramType::Tram ? ASSET_PART_TRAM : ASSET_PART_ROAD)) == 0) continue;
				if (GetRoadOwner(end, rtt) == giver) SetRoadOwner(end, rtt, receiver);
			}
			if ((it->second & ASSET_PART_TILE) != 0 && IsTileOwner(end, giver)) SetTileOwner(end, receiver);
		}
		AddRoadTunnelBridgeInfrastructure(tile, other);
	}
}

/** Move the groups, vehicles and replacement rules of the plan. */
static void TransferAssetVehicles(const AssetTransferPlan &plan, const AssetVehicles &vehicles, CompanyID receiver)
{
	Company *from = Company::Get(plan.giver);
	Company *to = Company::Get(receiver);

	/* Take the vehicles out of the figures of the giver while their groups are still as they were. */
	for (Vehicle *v : vehicles.moved) {
		for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
			if (u->IsEngineCountable()) GroupStatistics::CountEngine(u, -1);
		}
		if (v->IsPrimaryVehicle()) {
			GroupStatistics::CountVehicle(v, -1);
			from->freeunits[v->type].ReleaseID(v->unitnumber);
		}
	}

	/* Groups, parents before their subgroups. */
	std::map<GroupID, GroupID> new_id; // Group of the giver to the group of the receiver.
	const std::set<GroupID> moved_set(plan.moved_groups.begin(), plan.moved_groups.end());
	std::vector<GroupID> all = plan.moved_groups;
	all.insert(all.end(), plan.copied_groups.begin(), plan.copied_groups.end());
	std::ranges::stable_sort(all, {}, [](GroupID id) { return GetGroupDepth(Group::Get(id)); });

	std::map<GroupID, GroupID> old_parent;
	for (const Group *g : Group::Iterate()) {
		if (g->owner == plan.giver) old_parent[g->index] = g->parent;
	}
	auto find_parent = [&](GroupID parent) {
		for (uint i = 0; parent != GroupID::Invalid() && i < 1000; i++) {
			auto it = new_id.find(parent);
			if (it != new_id.end()) return it->second;
			parent = old_parent[parent];
		}
		return GroupID::Invalid();
	};

	for (GroupID id : all) {
		Group *g = Group::Get(id);
		const GroupID parent = find_parent(old_parent[id]);
		if (moved_set.contains(id)) {
			from->freegroups.ReleaseID(g->number);
			g->owner = receiver;
			g->number = to->freegroups.UseID(to->freegroups.NextID());
			g->parent = parent;
			new_id[id] = id;
		} else {
			Group *copy = Group::Create(receiver, g->vehicle_type);
			copy->name = g->name;
			copy->livery = g->livery;
			copy->flags = g->flags;
			copy->folded_mask = g->folded_mask;
			copy->number = to->freegroups.UseID(to->freegroups.NextID());
			copy->parent = parent;
			new_id[id] = copy->index;
		}
	}

	/* Groups which stay below a group which left move up. */
	for (Group *g : Group::Iterate()) {
		if (g->owner != plan.giver) continue;
		for (uint i = 0; g->parent != GroupID::Invalid() && moved_set.contains(g->parent) && i < 1000; i++) {
			g->parent = old_parent[g->parent];
		}
	}

	/* Rules for replacing engines follow their groups. */
	for (const auto &[old_group, group] : new_id) {
		struct Rule {
			EngineID from;
			EngineID to;
			bool replace_when_old;
		};
		std::vector<Rule> rules;
		for (const EngineRenew *er = from->engine_renew_list; er != nullptr; er = er->next) {
			if (er->group_id == old_group) rules.push_back({er->from, er->to, er->replace_when_old});
		}
		for (const Rule &rule : rules) {
			AddEngineReplacementForCompany(to, rule.from, rule.to, group, rule.replace_when_old, DoCommandFlag::Execute);
			if (moved_set.contains(old_group)) RemoveEngineReplacementForCompany(from, rule.from, old_group, DoCommandFlag::Execute);
		}
		/* Templates belong to the giver. */
		if (moved_set.contains(old_group)) RemoveTemplateReplacement(old_group);
	}

	for (Vehicle *v : vehicles.moved) {
		auto group = new_id.find(v->group_id);
		const GroupID target = group != new_id.end() ? group->second : DEFAULT_GROUP;
		if (v->IsPrimaryVehicle() && !v->ServiceIntervalIsCustom()) {
			v->SetServiceInterval(CompanyServiceInterval(to, v->type));
			v->SetServiceIntervalIsPercent(to->settings.vehicle.servint_ispercent);
		}
		for (Vehicle *u = v; u != nullptr; u = u->Next()) {
			u->owner = receiver;
			u->group_id = target;
			u->colourmap = PAL_NONE;
			u->InvalidateNewGRFCache();
			u->InvalidateImageCache();
		}
		for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
			if (u->IsEngineCountable()) GroupStatistics::CountEngine(u, 1);
		}
		if (v->IsPrimaryVehicle()) {
			GroupStatistics::CountVehicle(v, 1);
			v->unitnumber = to->freeunits[v->type].UseID(to->freeunits[v->type].NextID());
		}
		for (WindowClass wc : {WindowClass::VehicleView, WindowClass::VehicleDetails, WindowClass::VehicleOrders, WindowClass::VehicleTimetable, WindowClass::VehicleRefit}) {
			CloseWindowById(wc, v->index);
		}
	}

	ReindexTemplateReplacements();
}

/** Move the past earnings of the moved vehicles, or the share system would count them for both companies. */
static void TransferAssetEarnings(const AssetTransferPlan &plan, CompanyID receiver)
{
	if (plan.profit_share == 0) return;
	Company *from = Company::Get(plan.giver);
	Company *to = Company::Get(receiver);
	if (to->share_history.size() < from->share_history.size()) to->share_history.resize(from->share_history.size());
	/* Expenses are not positive. Split into thousands, so that neither the product nor a sign overflows. */
	auto part = [&](Money amount) {
		const int64_t value = static_cast<int64_t>(amount);
		return Money{value / 1000 * plan.profit_share + value % 1000 * static_cast<int64_t>(plan.profit_share) / 1000};
	};
	for (size_t i = 0; i < from->share_history.size(); i++) {
		const Money income = part(from->share_history[i].income);
		const Money expenses = part(from->share_history[i].expenses);
		from->share_history[i].income -= income;
		from->share_history[i].expenses -= expenses;
		to->share_history[i].income += income;
		to->share_history[i].expenses += expenses;
	}
}

/**
 * Carry out a plan. Money is not moved here.
 * @param plan The plan.
 * @param vehicles The vehicles of the plan.
 * @param receiver The company which gets the property, for a new subsidiary the one just founded.
 */
static void ExecuteAssetTransfer(const AssetTransferPlan &plan, const AssetVehicles &vehicles, CompanyID receiver)
{
	const CompanyID giver = plan.giver;

	/* Permissions come first, so that nothing is ever on property it may not use. */
	for (const AssetAgreement &a : plan.agreements) {
		AddInfraAgreement(a.first == ASSET_NEW_COMPANY ? receiver : a.first, a.second == ASSET_NEW_COMPANY ? receiver : a.second, a.types);
	}

	ClearOrderDestinationRefcountMap();
	SplitAssetOrders(vehicles);
	TransferAssetVehicles(plan, vehicles, receiver);
	TransferAssetTiles(plan, receiver);

	for (const AssetStation &entry : plan.stations) {
		if (!entry.moves) continue;
		BaseStation *st = BaseStation::Get(entry.station);
		st->owner = receiver;
		if (st->facilities.Test(StationFacility::Airport)) {
			Company::Get(giver)->infrastructure.airport--;
			Company::Get(receiver)->infrastructure.airport++;
		}
		st->UpdateVirtCoord();
		CloseWindowById(WindowClass::StationView, entry.station);
		CloseWindowById(WindowClass::WaypointView, entry.station);
	}
	for (const auto &[tile, parts] : plan.tiles) {
		if (IsDepotTile(tile)) CloseWindowById(WindowClass::VehicleDepot, tile.base());
	}

	IntialiseOrderDestinationRefcountMap();
	OrderBackup::Reset();
	ResetSharePropertyDisplay();
	TransferAssetEarnings(plan, receiver);

	Company::Get(giver)->current_loan -= plan.debt;
	Company::Get(receiver)->current_loan += plan.debt;
	for (CompanyID company : {giver, receiver}) InvalidateCompanyWindows(Company::Get(company), true);

	/* The property the receiver got for nothing answers for the debts of the giver, should it go bankrupt. Money does not,
	 * as only own funds can be given away, but capital which comes with a loan makes up for that much of it. */
	NoteAssetReceipt(giver, receiver, plan.value - plan.price - std::max<Money>(plan.debt - plan.capital, 0));

	UpdateAllBlockSignals();
	YapfNotifyTrackLayoutChange(INVALID_TILE, INVALID_TRACK);
	NotifyRoadLayoutChanged();

	GroupStatistics::UpdateProfits();
	for (CompanyID company : {giver, receiver}) {
		GroupStatistics::UpdateAutoreplace(company);
		UpdateCompanyGroupLiveries(Company::Get(company));
		DirtyCompanyInfrastructureWindows(company);
		SetWindowDirty(WindowClass::Company, company);
	}
	for (WindowClass wc : {WindowClass::TrainList, WindowClass::RoadVehicleList, WindowClass::ShipList, WindowClass::AircraftList, WindowClass::StationList, WindowClass::DepartureBoard}) {
		InvalidateWindowClassesData(wc);
	}
	InvalidateShareWindows();
	MarkWholeScreenDirty();
	extern void MarkAllViewportMapLandscapesDirty();
	MarkAllViewportMapLandscapesDirty();
}

/* Commands. */

static void SerialiseSelection(std::vector<uint8_t> &out, const AssetSelection &selection)
{
	out.clear();
	selection.Serialise(BufferSerialisationRef(out));
}

static bool DeserialiseSelection(const std::vector<uint8_t> &data, AssetSelection &selection)
{
	DeserialisationBuffer buffer(data.data(), data.size());
	return selection.Deserialise(buffer, {}) && !buffer.error;
}

/**
 * Found a wholly owned subsidiary and move property to it.
 * @param flags operation to perform
 * @param capital money the subsidiary starts with
 * @param debt loan which the subsidiary takes over
 * @param selection what moves
 * @return the cost of this operation or an error
 */
CommandCost CmdAssetSpinoff(DoCommandFlags flags, Money capital, Money debt, const AssetSelection &selection)
{
	AssetTransferPlan plan;
	AssetVehicles vehicles;
	CommandCost ret = PlanAsset(plan, vehicles, _current_company, ASSET_NEW_COMPANY, capital, selection, debt);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		const Company *c = FoundShareSubsidiary(plan.giver, capital);
		ExecuteAssetTransfer(plan, vehicles, c->index);
	}
	return CommandCost(ExpensesType::Other, capital);
}

/**
 * Hand property to another company. A wholly owned subsidiary gets it at once, any other company gets an offer which it
 * may accept.
 * @param flags operation to perform
 * @param dest the other company
 * @param price price of the property
 * @param debt loan which the other company takes over
 * @param selection what moves
 * @return the cost of this operation or an error
 */
CommandCost CmdAssetTransfer(DoCommandFlags flags, CompanyID dest, Money price, Money debt, const AssetSelection &selection)
{
	if (!Company::IsValidID(dest)) return CMD_ERROR;
	AssetTransferPlan plan;
	AssetVehicles vehicles;
	CommandCost ret = PlanAsset(plan, vehicles, _current_company, dest, price, selection, debt);
	if (ret.Failed()) return ret;

	if (HasFullShareControl(plan.giver, dest)) {
		if (flags.Test(DoCommandFlag::Execute)) {
			ExecuteAssetTransfer(plan, vehicles, dest);
			SubtractMoneyFromCompany(dest, CommandCost(ExpensesType::Other, price + plan.receiver_payment));
			_share_state.market_cash += plan.giver_payment + plan.receiver_payment;
		}
		return CommandCost(ExpensesType::Other, plan.giver_payment - price);
	}

	if (std::ranges::count(_share_state.asset_offers, plan.giver, &AssetOffer::seller) >= MAX_SHARE_OFFERS_PER_COMPANY) {
		return CommandCost(STR_ERROR_SHARES_TOO_MANY_OFFERS);
	}
	if (flags.Test(DoCommandFlag::Execute)) {
		const ShareOfferID id = GetNextShareID();
		_share_state.next_id = id + 1;
		AssetOffer &offer = _share_state.asset_offers.emplace_back();
		offer.id = id;
		offer.seller = plan.giver;
		offer.buyer = dest;
		offer.price = price;
		offer.debt = debt;
		offer.max_payment = plan.giver_payment;
		offer.signature = plan.signature;
		SerialiseSelection(offer.selection, selection);
		AddAssetOfferNews(offer);
		InvalidateShareWindows();
	}
	return CommandCost();
}

/**
 * Accept, reject or withdraw an offer of property.
 * @param flags operation to perform
 * @param id the offer
 * @param action what to do with it
 * @param max_payment most to pay to the stock market when accepting
 * @return the cost of this operation or an error
 */
CommandCost CmdAssetOfferRespond(DoCommandFlags flags, ShareOfferID id, ShareOfferAction action, Money max_payment)
{
	if (!_settings_game.economy.allow_shares || !Company::IsValidID(_current_company)) return CMD_ERROR;
	auto it = std::ranges::find(_share_state.asset_offers, id, &AssetOffer::id);
	if (it == _share_state.asset_offers.end()) return CommandCost(STR_ERROR_ASSET_NO_OFFER);
	const AssetOffer offer = *it;

	switch (action) {
		case ShareOfferAction::Cancel:
			if (offer.seller != _current_company) return CMD_ERROR;
			break;
		case ShareOfferAction::Reject:
			if (offer.buyer != _current_company) return CMD_ERROR;
			break;
		case ShareOfferAction::Accept:
			if (offer.buyer != _current_company) return CMD_ERROR;
			break;
		default:
			return CMD_ERROR;
	}

	if (action != ShareOfferAction::Accept) {
		if (flags.Test(DoCommandFlag::Execute)) {
			_share_state.asset_offers.erase(it);
			InvalidateShareWindows();
		}
		return CommandCost();
	}

	AssetSelection selection;
	if (!DeserialiseSelection(offer.selection, selection)) return CMD_ERROR;
	AssetTransferPlan plan;
	AssetVehicles vehicles;
	CommandCost ret = PlanAsset(plan, vehicles, offer.seller, offer.buyer, offer.price, selection, offer.debt);
	if (ret.Failed()) return ret;
	if (plan.signature != offer.signature) return CommandCost(STR_ERROR_ASSET_CHANGED);
	if (plan.giver_payment > offer.max_payment || plan.receiver_payment > max_payment) return CommandCost(STR_ERROR_ASSET_CHANGED);

	if (flags.Test(DoCommandFlag::Execute)) {
		_share_state.asset_offers.erase(std::ranges::find(_share_state.asset_offers, id, &AssetOffer::id));
		ExecuteAssetTransfer(plan, vehicles, offer.buyer);
		SubtractMoneyFromCompany(offer.seller, CommandCost(ExpensesType::Other, plan.giver_payment - offer.price));
		_share_state.market_cash += plan.giver_payment + plan.receiver_payment;
		InvalidateShareWindows();
	}
	return CommandCost(ExpensesType::Other, offer.price + plan.receiver_payment);
}
