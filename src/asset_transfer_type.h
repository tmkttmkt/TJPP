/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file asset_transfer_type.h The selection of property to move to another company. */

#ifndef ASSET_TRANSFER_TYPE_H
#define ASSET_TRANSFER_TYPE_H

#include "core/serialisation.hpp"
#include "group_type.h"
#include "tile_type.h"
#include <array>
#include <vector>

/** Parts of the business which are selected separately. */
enum class AssetDepartment : uint8_t {
	Rail,  ///< Railways.
	Tram,  ///< Tramways.
	Road,  ///< Roads, buses and lorries.
	Water, ///< Canals, docks and ships.
	Air,   ///< Airports and aircraft.
	Other, ///< Property of no transport department. It has no vehicles.
	Stops, ///< Bus and truck stops, excluding tram stops.
	End,   ///< End marker.
};

static constexpr size_t ASSET_LAND_DEPARTMENTS = to_underlying(AssetDepartment::End);
static constexpr size_t ASSET_VEHICLE_DEPARTMENTS = to_underlying(AssetDepartment::Other);
static constexpr size_t MAX_ASSET_RECTS = 64;    ///< Most areas of one department in one selection.
static constexpr size_t MAX_ASSET_GROUPS = 1024; ///< Most groups of one department in one selection.
static constexpr size_t MAX_ASSET_SECTIONS = 64; ///< Most track sections chosen one by one in one selection.

/** How much of one kind of property is selected. */
enum class AssetSelectMode : uint8_t {
	None, ///< Nothing.
	Some, ///< The listed areas or groups.
	All,  ///< Everything.
	End,  ///< End marker.
};

/** An area which is added to or taken out of the selection. */
struct AssetArea {
	TileIndex start{};     ///< One corner.
	TileIndex end{};       ///< The opposite corner.
	bool subtract = false; ///< Take the area out instead of adding it.
};

/** Land and facilities of one department. */
struct AssetLandSelection {
	AssetSelectMode mode = AssetSelectMode::None; ///< How much.
	std::vector<AssetArea> areas;                 ///< For #AssetSelectMode::Some, applied in order.
};

/** Vehicles of one department. */
struct AssetVehicleSelection {
	AssetSelectMode mode = AssetSelectMode::None; ///< How much.
	bool ungrouped = false;                       ///< For #AssetSelectMode::Some, the vehicles without a group.
	std::vector<GroupID> groups;                  ///< For #AssetSelectMode::Some, groups with their subgroups.
};

/** A section of track without station or depot which moves as a whole, see #FindAssetSections. */
struct AssetSection {
	AssetDepartment department{}; ///< #AssetDepartment::Rail or #AssetDepartment::Tram.
	TileIndex tile{};             ///< One tile of the section.

	bool operator==(const AssetSection &) const = default;
};

/** What of the property of a company is to be moved. */
struct AssetSelection {
	static constexpr bool command_payload_as_ref = true;

	bool legacy_stops = false; ///< Saved offer from before stops and road surfaces could be selected separately.
	bool fill_gaps = true;     ///< Also move the track without station or depot which would be cut off between moving track.
	std::vector<AssetSection> sections; ///< Track sections which move apart from the areas.

	std::array<AssetLandSelection, ASSET_LAND_DEPARTMENTS> land{};            ///< By department.
	std::array<AssetVehicleSelection, ASSET_VEHICLE_DEPARTMENTS> vehicles{};  ///< By department.

	AssetLandSelection &Land(AssetDepartment d) { return this->land[to_underlying(d)]; }
	const AssetLandSelection &Land(AssetDepartment d) const { return this->land[to_underlying(d)]; }
	AssetVehicleSelection &Vehicles(AssetDepartment d) { return this->vehicles[to_underlying(d)]; }
	const AssetVehicleSelection &Vehicles(AssetDepartment d) const { return this->vehicles[to_underlying(d)]; }

	bool IsTileSelected(AssetDepartment d, TileIndex tile) const;
	bool IsTileSubtracted(AssetDepartment d, TileIndex tile) const;

	void Serialise(BufferSerialisationRef buffer) const;
	bool Deserialise(DeserialisationBuffer &buffer, StringValidationSettings default_string_validation);
	void fmt_format_value(struct format_target &buf) const;
};

#endif /* ASSET_TRANSFER_TYPE_H */
