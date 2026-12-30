/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 */

/** @file asset_transfer.cpp Tests for moving property between companies and access agreements. */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "mock_environment.h"
#include "../asset_transfer.h"
#include "../asset_transfer_cmd.h"
#include "../clear_map.h"
#include "../company_manager_face.h"
#include "../command_func.h"
#include "../company_cmd.h"
#include "../misc_cmd.h"
#include "../rail.h"
#include "../road_func.h"
#include "../roadstop_base.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../core/backup_type.hpp"
#include "../depot_base.h"
#include "../economy_func.h"
#include "../infrastructure_func.h"
#include "../map_func.h"
#include "../network/network.h"
#include "../rail_map.h"
#include "../share_base.h"
#include "../share_cmd.h"
#include "../share_func.h"
#include "../station_base.h"
#include "../station_map.h"
#include "../train.h"
#include "../waypoint_base.h"
#include "../bridge_map.h"
#include "../road_map.h"
#include "../signal_func.h"
#include "../vehicle_func.h"
#include "../water_map.h"
#include "../tile_type.h"

#include <random>

#include "table/strings.h"

#include "../safeguards.h"

void ChangeOwnershipOfCompanyItems(Owner old_owner, Owner new_owner);

namespace {

/** A map with a railway of the first company: a station on the tiles 5 to 7, track up to tile 20, a depot on tile 21. */
struct AssetTestWorld {
	static constexpr uint Y = 10;
	static constexpr uint RAIL_TILES = 17; ///< Tracks of the line: tiles 5 to 21.

	AutoRestoreBackup<EconomySettings> economy{_settings_game.economy, _settings_game.economy};
	AutoRestoreBackup<VehicleSettings> vehicle{_settings_game.vehicle, _settings_game.vehicle};
	AutoRestoreBackup<CompanyID> current{_current_company, CompanyID(0)};
	AutoRestoreBackup<bool> headless{_network_dedicated, true}; // Moving a station would otherwise lay out its sign.
	std::vector<Company *> companies;
	Station *station = nullptr;

	AssetTestWorld(uint count = 2)
	{
		MockEnvironment::Instance();
		ResetFaces(); // A new company gets a manager face.
		AllocateMap(64, 64);
		for (TileIndex t(0); t < Map::Size(); ++t) MakeClear(t, ClearGround::Grass, 3);
		_settings_game.economy.allow_shares = true;
		_settings_game.economy.give_money = true;
		_settings_game.difficulty.infinite_money = false;
		for (bool &b : _settings_game.economy.infrastructure_sharing) b = false;
		_settings_game.vehicle.max_trains = 500;
		InitializeShares();
		for (uint i = 0; i < count; i++) {
			Company *c = Company::CreateAtIndex(CompanyID(i));
			c->money = 1000000;
			c->name = "Company";
			c->president_name = "President";
			this->companies.push_back(c);
		}

		this->station = Station::Create(Tile(5));
		this->station->owner = CompanyID(0);
		this->station->facilities.Set(StationFacility::Train);
		for (uint x = 5; x <= 7; x++) MakeRailStation(Tile(x), CompanyID(0), this->station->index, Axis::X, 0, RailType(0));
		for (uint x = 8; x <= 20; x++) MakeRailNormal(Tile(x), CompanyID(0), TRACK_BIT_X, RailType(0));
		const Depot *depot = Depot::Create(Tile(21));
		MakeRailDepot(Tile(21), CompanyID(0), depot->index, DiagDirection::NE, RailType(0));
		this->companies[0]->infrastructure.rail[0] = RAIL_TILES;
		this->companies[0]->infrastructure.station = 3;
	}

	~AssetTestWorld()
	{
		_vehicle_pool.CleanPool();
		ResetVehicleHash();
		_station_pool.CleanPool();
		_roadstop_pool.CleanPool();
		_depot_pool.CleanPool();
		_company_pool.CleanPool();
		InitializeShares();
		DeallocateMap();
	}

	static TileIndex Tile(uint x) { return TileXY(x, Y); }
	Company *operator[](uint i) { return this->companies[i]; }

	/** Make a company a wholly owned subsidiary of the first one. Property is then moved to it at once. */
	void MakeSubsidiary(uint company)
	{
		Company *c = this->companies[company];
		REQUIRE(c->shares.Move(c->index, CompanyID(0), c->shares.Issued()));
		REQUIRE(HasFullShareControl(CompanyID(0), c->index));
	}

	Train *AddTrain(uint owner, uint x)
	{
		Train *t = Train::Create();
		t->owner = CompanyID(owner);
		t->tile = Tile(x);
		t->SetFrontEngine();
		t->SetEngine();
		t->track = TRACK_BIT_X;
		t->value = 1000;
		t->x_pos = x * TILE_SIZE + TILE_SIZE / 2;
		t->y_pos = Y * TILE_SIZE + TILE_SIZE / 2;
		t->UpdatePosition();
		return t;
	}
};

/** Everything of the railway between two tiles of the line. */
AssetSelection RailArea(uint from, uint to)
{
	AssetSelection s;
	AssetLandSelection &land = s.Land(AssetDepartment::Rail);
	land.mode = AssetSelectMode::Some;
	land.areas.push_back({AssetTestWorld::Tile(from), AssetTestWorld::Tile(to), false});
	return s;
}

template <Commands Tcmd, typename... Targs>
CommandCost RunAsCompany(uint company, Targs... args)
{
	_current_company = CompanyID(company);
	return Command<Tcmd>::Do(DoCommandFlag::Execute, args...);
}

} // namespace

TEST_CASE("Asset transfer - access agreements between two companies", "[shares][assets]")
{
	AssetTestWorld w(4);
	const CompanyID a(0), b(1), c(2), d(3);

	CHECK_FALSE(IsInfraUsageAllowed(VehicleType::Train, b, a));
	CHECK_FALSE(IsOneSignalBlock(a, b));
	AddInfraAgreement(a, b, 1U << to_underlying(VehicleType::Train));
	AddInfraAgreement(c, b, 1U << to_underlying(VehicleType::Train));
	CHECK(IsInfraUsageAllowed(VehicleType::Train, b, a));
	CHECK(IsInfraUsageAllowed(VehicleType::Train, a, b));
	CHECK_FALSE(IsInfraUsageAllowed(VehicleType::Road, b, a));
	/* Permission is between two companies only, but track which one of them may join is one signal block. */
	CHECK_FALSE(IsInfraUsageAllowed(VehicleType::Train, c, a));
	CHECK(IsOneSignalBlock(a, c));
	CHECK_FALSE(IsOneSignalBlock(a, d));

	/* The successor keeps the agreements, without one with itself. */
	InheritInfraAgreements(b, c);
	CHECK(IsInfraUsageAllowed(VehicleType::Train, c, a));
	CHECK_FALSE(IsInfraUsageAllowed(VehicleType::Train, b, a));
	CHECK(_share_state.agreements.size() == 1);

	RemoveInfraAgreements(c);
	CHECK(_share_state.agreements.empty());
	CHECK_FALSE(IsOneSignalBlock(a, c));
}

TEST_CASE("Asset transfer - areas and the stored form of a selection", "[shares][assets]")
{
	AssetTestWorld w;
	AssetSelection s = RailArea(5, 20);
	s.Land(AssetDepartment::Rail).areas.push_back({w.Tile(10), w.Tile(12), true});
	s.Vehicles(AssetDepartment::Rail).mode = AssetSelectMode::Some;
	s.Vehicles(AssetDepartment::Rail).ungrouped = true;
	s.Land(AssetDepartment::Water).mode = AssetSelectMode::All;

	CHECK(s.IsTileSelected(AssetDepartment::Rail, w.Tile(5)));
	CHECK_FALSE(s.IsTileSelected(AssetDepartment::Rail, w.Tile(11)));
	CHECK_FALSE(s.IsTileSelected(AssetDepartment::Rail, w.Tile(21)));
	CHECK(s.IsTileSelected(AssetDepartment::Water, w.Tile(21)));
	CHECK_FALSE(s.IsTileSelected(AssetDepartment::Road, w.Tile(5)));

	std::vector<uint8_t> data;
	s.Serialise(BufferSerialisationRef(data));
	DeserialisationBuffer buffer(data.data(), data.size());
	AssetSelection loaded;
	REQUIRE(loaded.Deserialise(buffer, {}));
	CHECK_FALSE(loaded.IsTileSelected(AssetDepartment::Rail, w.Tile(11)));
	CHECK(loaded.IsTileSelected(AssetDepartment::Rail, w.Tile(13)));
	CHECK(loaded.Vehicles(AssetDepartment::Rail).ungrouped);
	CHECK(loaded.Land(AssetDepartment::Water).mode == AssetSelectMode::All);

	DeserialisationBuffer truncated(data.data(), data.size() / 2);
	AssetSelection broken;
	const bool read = broken.Deserialise(truncated, {});
	CHECK((!read || truncated.error));
}

TEST_CASE("Asset transfer - which department decides about a station", "[shares][assets]")
{
	AssetTestWorld w;
	Station *st = w.station;
	st->facilities = {};
	st->facilities.Set(StationFacility::BusStop);
	CHECK(GetAssetStationDepartment(st->index) == AssetDepartment::Stops);
	st->facilities.Set(StationFacility::Dock);
	CHECK(GetAssetStationDepartment(st->index) == AssetDepartment::Water);
	st->facilities.Set(StationFacility::Train);
	CHECK(GetAssetStationDepartment(st->index) == AssetDepartment::Rail);
	st->facilities.Set(StationFacility::Airport);
	CHECK(GetAssetStationDepartment(st->index) == AssetDepartment::Air);

	/* A station with an airport does not move by the choice of the railway. */
	AssetTransferPlan plan;
	AssetSelection s = RailArea(5, 21);
	REQUIRE(PlanAssetTransfer(plan, CompanyID(0), CompanyID(1), 0, s).Succeeded());
	REQUIRE(plan.stations.size() == 1);
	CHECK_FALSE(plan.stations[0].moves);
	CHECK_FALSE(plan.tiles.contains(w.Tile(5)));
	CHECK(plan.tiles.contains(w.Tile(8)));
}

TEST_CASE("Asset transfer - a station moves as a whole", "[shares][assets]")
{
	AssetTestWorld w;
	AssetTransferPlan plan;
	REQUIRE(PlanAssetTransfer(plan, CompanyID(0), CompanyID(1), 0, RailArea(7, 9)).Succeeded());
	CHECK(plan.tiles.size() == 5);
	CHECK(plan.tiles.contains(w.Tile(5)));
	CHECK(plan.tiles.contains(w.Tile(9)));
	CHECK_FALSE(plan.tiles.contains(w.Tile(10)));
}

/* Founding a company names it, which needs a language, so the spin-off command is only run without executing it
 * here. The transfer to an existing subsidiary takes the same path afterwards. */
TEST_CASE("Asset transfer - a subsidiary gets part of the railway", "[shares][assets]")
{
	AssetTestWorld w;
	_current_company = CompanyID(0);
	CHECK(Command<Commands::AssetSpinoff>::Do(DoCommandFlags{}, Money{0}, Money{0}, RailArea(5, 14)).Failed());
	CHECK(Command<Commands::AssetSpinoff>::Do(DoCommandFlags{}, Money{100000}, Money{0}, AssetSelection{}).GetErrorMessage() == STR_ERROR_ASSET_NOTHING_SELECTED);
	CHECK(Command<Commands::AssetSpinoff>::Do(DoCommandFlags{}, Money{100000}, Money{0}, RailArea(5, 14)).Succeeded());
	CHECK(GetTileOwner(w.Tile(5)) == CompanyID(0));

	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, sub, Money{0}, Money{0}, RailArea(5, 14)).Succeeded());
	CHECK(_share_state.asset_offers.empty());
	for (uint x = 5; x <= 14; x++) CHECK(GetTileOwner(w.Tile(x)) == sub);
	for (uint x = 15; x <= 21; x++) CHECK(GetTileOwner(w.Tile(x)) == CompanyID(0));
	CHECK(w.station->owner == sub);
	CHECK(w[1]->infrastructure.rail[0] == 10);
	CHECK(w[0]->infrastructure.rail[0] == AssetTestWorld::RAIL_TILES - 10);
	/* Without vehicles nobody needs access. */
	CHECK(_share_state.agreements.empty());
}

/** Rail land of several stretches of the line, each given by its ends. */
AssetSelection RailStretches(std::initializer_list<std::pair<uint, uint>> stretches)
{
	AssetSelection s;
	AssetLandSelection &land = s.Land(AssetDepartment::Rail);
	land.mode = AssetSelectMode::Some;
	for (const auto &[from, to] : stretches) land.areas.push_back({AssetTestWorld::Tile(from), AssetTestWorld::Tile(to), false});
	return s;
}

TEST_CASE("Asset transfer - a gap between moving track is closed", "[shares][assets]")
{
	AssetTestWorld w(3);
	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	AssetTransferPlan plan;
	AssetSelection selection = RailStretches({{5, 9}, {11, 21}});

	SECTION("a tile left out between two stretches goes along and is paid for") {
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, selection).Succeeded());
		CHECK(plan.filled == std::set<TileIndex>{w.Tile(10)});
		CHECK(plan.tiles.contains(w.Tile(10)));
		REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, sub, Money{0}, Money{0}, selection).Succeeded());
		CHECK(GetTileOwner(w.Tile(10)) == sub);
		CHECK(w[1]->infrastructure.rail[0] == AssetTestWorld::RAIL_TILES);
		CHECK(w[0]->infrastructure.rail[0] == 0);
	}

	SECTION("it stays when this is turned off") {
		selection.fill_gaps = false;
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, selection).Succeeded());
		CHECK(plan.filled.empty());
		CHECK_FALSE(plan.tiles.contains(w.Tile(10)));
		CHECK(plan.open_gaps == 1);
		CHECK(plan.left_over.contains(w.Tile(10)));
	}

	SECTION("an area which was taken out is left alone") {
		selection = RailArea(5, 21);
		selection.Land(AssetDepartment::Rail).areas.push_back({w.Tile(10), w.Tile(10), true});
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, selection).Succeeded());
		CHECK_FALSE(plan.tiles.contains(w.Tile(10)));
		CHECK(plan.kept_out_sections == 1);
	}

	SECTION("a third company connected to the gap keeps it") {
		MakeRailNormal(TileXY(10, AssetTestWorld::Y + 1), CompanyID(2), TRACK_BIT_Y, RailType(0));
		MakeRailNormal(w.Tile(10), CompanyID(0), TRACK_BIT_X | TRACK_BIT_LEFT, RailType(0));
		MakeRailNormal(TileXY(10, AssetTestWorld::Y - 1), CompanyID(2), TRACK_BIT_Y, RailType(0));
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, selection).Succeeded());
		CHECK_FALSE(plan.tiles.contains(w.Tile(10)));
		CHECK(plan.shared_sections == 1);
	}

	SECTION("a waypoint in the gap moves as a whole") {
		Waypoint *wp = Waypoint::Create(w.Tile(10));
		wp->owner = CompanyID(0);
		wp->facilities.Set(StationFacility::Train);
		wp->train_station = TileArea(w.Tile(10), 1, 1);
		MakeRailWaypoint(w.Tile(10), CompanyID(0), wp->index, Axis::X, 0, RailType(0));
		REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, sub, Money{0}, Money{0}, selection).Succeeded());
		CHECK(wp->owner == sub);
		CHECK(GetTileOwner(w.Tile(10)) == sub);
		_station_pool.CleanPool();
		w.station = nullptr;
	}
}

TEST_CASE("Asset transfer - dead ends and track with stations are only reported", "[shares][assets]")
{
	AssetTestWorld w(2);
	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	AssetTransferPlan plan;

	SECTION("a dead end stays, however short") {
		MakeClear(w.Tile(21), ClearGround::Grass, 3);
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(5, 18)).Succeeded());
		CHECK(plan.filled.empty());
		CHECK(plan.dead_ends == 1);
		CHECK(plan.left_over == std::set<TileIndex>{w.Tile(19), w.Tile(20)});
	}

	SECTION("a station between moving track stays") {
		MakeRailNormal(w.Tile(3), CompanyID(0), TRACK_BIT_X, RailType(0));
		MakeRailNormal(w.Tile(4), CompanyID(0), TRACK_BIT_X, RailType(0));
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailStretches({{3, 4}, {8, 21}})).Succeeded());
		CHECK(plan.filled.empty());
		CHECK_FALSE(plan.tiles.contains(w.Tile(5)));
		CHECK(plan.station_sections == 1);
	}

	SECTION("track which leads nowhere for the receiver is reported") {
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(10, 12)).Succeeded());
		CHECK(plan.stray_sections == 1);
	}

	SECTION("a gap up to track which the receiver has is closed") {
		for (uint x = 15; x <= 20; x++) SetTileOwner(w.Tile(x), sub);
		MakeClear(w.Tile(21), ClearGround::Grass, 3);
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(5, 13)).Succeeded());
		CHECK(plan.filled == std::set<TileIndex>{w.Tile(14)});
		CHECK(plan.stray_sections == 0);
	}
}

TEST_CASE("Asset transfer - track left in another company's line can be found and moved", "[shares][assets]")
{
	AssetTestWorld w(2);
	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	for (uint x = 8; x <= 20; x++) {
		if (x != 10) SetTileOwner(w.Tile(x), sub);
	}

	const std::vector<AssetTrackSection> sections = FindAssetSections(CompanyID(0));
	REQUIRE(sections.size() == 1);
	CHECK(sections[0].section.department == AssetDepartment::Rail);
	CHECK(sections[0].section.tile == w.Tile(10));
	CHECK(sections[0].size == 1);
	CHECK(sections[0].company == sub);

	AssetSelection selection;
	selection.sections.push_back(sections[0].section);
	std::vector<uint8_t> data;
	selection.Serialise(BufferSerialisationRef(data));
	DeserialisationBuffer buffer(data.data(), data.size());
	AssetSelection loaded;
	REQUIRE(loaded.Deserialise(buffer, {}));
	CHECK(loaded.fill_gaps);
	CHECK(loaded.sections == selection.sections);

	REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, sub, Money{0}, Money{0}, loaded).Succeeded());
	CHECK(GetTileOwner(w.Tile(10)) == sub);
	CHECK(FindAssetSections(CompanyID(0)).empty());

	/* A selection stored without either of them is read as before. */
	selection.fill_gaps = false;
	selection.sections.clear();
	selection.Serialise(BufferSerialisationRef(data = {}));
	DeserialisationBuffer old(data.data(), data.size());
	REQUIRE(loaded.Deserialise(old, {}));
	CHECK_FALSE(loaded.fill_gaps);
	CHECK(data.front() == 0xF2);
}

/** Make a bridge ramp of the first company which only has the track along the bridge. */
static void MakeTestRamp(TileIndex tile, DiagDirection dir)
{
	MakeRailBridgeRamp(tile, CompanyID(0), 0, dir, RailType(0), false);
	SetCustomBridgeHeadTrackBits(tile, TRACK_BIT_X);
}

TEST_CASE("Asset transfer - a bridge only moves as a whole", "[shares][assets]")
{
	AssetTestWorld w;
	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	AssetTransferPlan plan;
	MakeTestRamp(w.Tile(10), DiagDirection::SW);
	MakeClear(w.Tile(11), ClearGround::Grass, 3);
	MakeTestRamp(w.Tile(12), DiagDirection::NE);

	SECTION("a bridge in a gap moves with both ends") {
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailStretches({{5, 9}, {13, 21}})).Succeeded());
		CHECK(plan.filled == std::set<TileIndex>{w.Tile(10), w.Tile(12)});
	}

	SECTION("a switch on one ramp does not take that end alone") {
		SetCustomBridgeHeadTrackBits(w.Tile(10), TRACK_BIT_X | TRACK_BIT_UPPER);
		MakeRailNormal(TileXY(10, AssetTestWorld::Y - 1), CompanyID(0), TRACK_BIT_Y, RailType(0));
		for (uint x = 14; x <= 21; x++) MakeClear(w.Tile(x), ClearGround::Grass, 3);
		AssetSelection selection = RailStretches({{5, 9}});
		selection.Land(AssetDepartment::Rail).areas.push_back({TileXY(10, AssetTestWorld::Y - 1), TileXY(10, AssetTestWorld::Y - 1), false});
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, selection).Succeeded());
		CHECK_FALSE(plan.tiles.contains(w.Tile(10)));
		CHECK_FALSE(plan.tiles.contains(w.Tile(12)));
		CHECK(plan.blocked_sections == 1);
	}

	SECTION("track under the bridge does not lead onto the ramp from behind") {
		MakeClear(w.Tile(12), ClearGround::Grass, 3);
		MakeTestRamp(w.Tile(14), DiagDirection::NE);
		MakeRailNormal(w.Tile(11), CompanyID(0), TRACK_BIT_X, RailType(0));
		for (uint x : {8, 9, 15, 16, 17}) SetTileOwner(w.Tile(x), sub);
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(11, 11)).Succeeded());
		CHECK(plan.filled.empty());
		CHECK_FALSE(plan.tiles.contains(w.Tile(10)));
	}
}

TEST_CASE("Asset transfer - only the way between the ends of a gap is taken", "[shares][assets]")
{
	AssetTestWorld w;
	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	AssetTransferPlan plan;
	const AssetSelection selection = RailStretches({{5, 9}, {11, 21}});

	SECTION("a branch which ends in a loop stays") {
		MakeRailNormal(w.Tile(10), CompanyID(0), TRACK_BIT_X | TRACK_BIT_LEFT, RailType(0));
		MakeRailNormal(TileXY(10, 9), CompanyID(0), TRACK_BIT_Y, RailType(0));
		MakeRailNormal(TileXY(10, 8), CompanyID(0), TRACK_BIT_LOWER | TRACK_BIT_LEFT, RailType(0));
		MakeRailNormal(TileXY(11, 8), CompanyID(0), TRACK_BIT_UPPER, RailType(0));
		MakeRailNormal(TileXY(11, 7), CompanyID(0), TRACK_BIT_RIGHT, RailType(0));
		MakeRailNormal(TileXY(10, 7), CompanyID(0), TRACK_BIT_LOWER, RailType(0));
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, selection).Succeeded());
		CHECK(plan.filled == std::set<TileIndex>{w.Tile(10)});
		CHECK(plan.dead_ends == 1);
		CHECK(plan.left_over.contains(TileXY(11, 7)));
	}

	SECTION("another track across the gap keeps it") {
		MakeRailNormal(w.Tile(10), CompanyID(0), TRACK_BIT_CROSS, RailType(0));
		MakeRailNormal(TileXY(10, 9), CompanyID(0), TRACK_BIT_Y, RailType(0));
		MakeRailNormal(TileXY(10, 11), CompanyID(0), TRACK_BIT_Y, RailType(0));
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, selection).Succeeded());
		CHECK_FALSE(plan.tiles.contains(w.Tile(10)));
		CHECK(plan.blocked_sections == 1);
	}

	SECTION("a waypoint does not take the other track along") {
		Waypoint *wp = Waypoint::Create(w.Tile(10));
		wp->owner = CompanyID(0);
		wp->facilities.Set(StationFacility::Train);
		wp->train_station = TileArea(w.Tile(10), 1, 2);
		MakeRailWaypoint(w.Tile(10), CompanyID(0), wp->index, Axis::X, 0, RailType(0));
		MakeRailWaypoint(TileXY(10, 11), CompanyID(0), wp->index, Axis::X, 0, RailType(0));
		REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, selection).Succeeded());
		CHECK_FALSE(plan.tiles.contains(w.Tile(10)));
		CHECK_FALSE(plan.tiles.contains(TileXY(10, 11)));
		CHECK(plan.blocked_sections == 1);
		_station_pool.CleanPool();
		w.station = nullptr;
	}

	SECTION("left over track which crosses a line with a depot is not listed") {
		for (uint x = 8; x <= 20; x++) {
			if (x != 10) SetTileOwner(w.Tile(x), sub);
		}
		MakeRailNormal(w.Tile(10), CompanyID(0), TRACK_BIT_CROSS, RailType(0));
		const Depot *depot = Depot::Create(TileXY(10, 11));
		MakeRailDepot(TileXY(10, 11), CompanyID(0), depot->index, DiagDirection::NW, RailType(0));
		CHECK(FindAssetSections(CompanyID(0)).empty());

		AssetSelection stale;
		stale.sections.push_back({AssetDepartment::Rail, w.Tile(10)});
		CHECK(PlanAssetTransfer(plan, CompanyID(0), sub, 0, stale).GetErrorMessage() == STR_ERROR_ASSET_SECTION_CHANGED);
	}
}

TEST_CASE("Asset transfer - signals are not left looking across companies", "[shares][assets]")
{
	AssetTestWorld w;
	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	AssetTransferPlan plan;
	AddSignalDependency(SignalReference(w.Tile(9), TRACK_X), SignalReference(w.Tile(15), TRACK_X));
	CHECK(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(5, 12)).GetErrorMessage() == STR_ERROR_ASSET_SIGNAL_LINKS);
	CHECK(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(5, 21)).Succeeded());
	FreeSignalDependencies();
}

TEST_CASE("Asset transfer - a new agreement does not let trains meet elsewhere", "[shares][assets]")
{
	AssetTestWorld w(3);
	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	w.AddTrain(0, 18);
	AssetTransferPlan plan;
	/* Far from the transfer, track of the two companies meets. */
	MakeRailNormal(TileXY(30, 20), CompanyID(0), TRACK_BIT_X, RailType(0));
	MakeRailNormal(TileXY(31, 20), sub, TRACK_BIT_X, RailType(0));
	REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(5, 14)).Succeeded());
	for (uint x : {30, 31}) {
		Train *t = w.AddTrain(x == 30 ? 0 : 1, x);
		t->tile = TileXY(x, 20);
		t->y_pos = 20 * TILE_SIZE + TILE_SIZE / 2;
		t->UpdatePosition();
	}
	CHECK(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(5, 14)).GetErrorMessage() == STR_ERROR_ASSET_TRAINS_COULD_COLLIDE);
}

TEST_CASE("Asset transfer - a gap in a tramway is closed", "[shares][assets]")
{
	AssetTestWorld w;
	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	AssetTransferPlan plan;
	for (uint x = 5; x <= 9; x++) MakeRoadNormal(TileXY(x, 30), ROAD_X, INVALID_ROADTYPE, ROADTYPE_TRAM, TownID(0), CompanyID(0), CompanyID(0));
	w[0]->infrastructure.road[ROADTYPE_TRAM] = 10;
	AssetSelection selection;
	AssetLandSelection &land = selection.Land(AssetDepartment::Tram);
	land.mode = AssetSelectMode::Some;
	land.areas.push_back({TileXY(5, 30), TileXY(6, 30), false});
	land.areas.push_back({TileXY(8, 30), TileXY(9, 30), false});
	REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, selection).Succeeded());
	CHECK(plan.filled == std::set<TileIndex>{TileXY(7, 30)});
	CHECK((plan.tiles.at(TileXY(7, 30)) & ASSET_PART_TRAM) != 0);
}

TEST_CASE("Asset transfer - a broken selection is rejected", "[shares][assets]")
{
	AssetTestWorld w;
	AssetSelection selection;
	selection.sections.push_back({AssetDepartment::Road, w.Tile(10)});
	std::vector<uint8_t> data;
	selection.Serialise(BufferSerialisationRef(data));
	DeserialisationBuffer buffer(data.data(), data.size());
	AssetSelection loaded;
	CHECK_FALSE(loaded.Deserialise(buffer, {}));
	CHECK(buffer.error);
}

TEST_CASE("Asset transfer - past earnings and expenses follow the moved vehicles", "[shares][assets]")
{
	AssetTestWorld w;
	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	Train *t = w.AddTrain(0, 18);
	t->profit_last_year = Money{1000} << 8;
	/* Expenses are stored as amounts which are not positive. */
	w[0]->share_history.assign(3, ShareMonth{Money{900}, Money{-500}, Money{0}});

	AssetSelection selection = RailArea(5, 21);
	selection.vehicles[to_underlying(AssetDepartment::Rail)].mode = AssetSelectMode::All;
	REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, sub, Money{0}, Money{0}, selection).Succeeded());

	CHECK(t->owner == sub);
	REQUIRE(w[1]->share_history.size() == 3);
	for (size_t i = 0; i < 3; i++) {
		CHECK(w[0]->share_history[i].income == 0);
		CHECK(w[0]->share_history[i].expenses == 0);
		CHECK(w[1]->share_history[i].income == 900);
		CHECK(w[1]->share_history[i].expenses == -500);
	}
}

TEST_CASE("Asset transfer - trains keep the track they can get to", "[shares][assets]")
{
	AssetTestWorld w(3);
	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	w.AddTrain(0, 18);
	REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, sub, Money{0}, Money{0}, RailArea(5, 14)).Succeeded());

	CHECK(IsInfraUsageAllowed(VehicleType::Train, CompanyID(0), sub));
	CHECK(IsOneSignalBlock(CompanyID(0), sub));
	CHECK_FALSE(IsInfraUsageAllowed(VehicleType::Train, CompanyID(2), sub));
	CHECK_FALSE(IsInfraUsageAllowed(VehicleType::Road, CompanyID(0), sub));
}

TEST_CASE("Asset transfer - an offer which the other company accepts", "[shares][assets]")
{
	AssetTestWorld w;
	_settings_game.economy.give_money = true;

	REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, CompanyID(1), Money{5000}, Money{0}, RailArea(15, 20)).Succeeded());
	REQUIRE(_share_state.asset_offers.size() == 1);
	const ShareOfferID offer = _share_state.asset_offers[0].id;
	CHECK(GetTileOwner(w.Tile(16)) == CompanyID(0));

	/* Only the company which was asked may accept. */
	CHECK(RunAsCompany<Commands::AssetOfferRespond>(0, offer, ShareOfferAction::Accept, Money{INT64_MAX}).Failed());

	/* What is offered may not change before it is accepted. */
	MakeRailNormal(w.Tile(17), CompanyID(0), TRACK_BIT_X | TRACK_BIT_Y, RailType(0));
	CHECK(RunAsCompany<Commands::AssetOfferRespond>(1, offer, ShareOfferAction::Accept, Money{INT64_MAX}).GetErrorMessage() == STR_ERROR_ASSET_CHANGED);
	MakeRailNormal(w.Tile(17), CompanyID(0), TRACK_BIT_X, RailType(0));

	const Money seller = w[0]->money;
	const Money buyer = w[1]->money;
	REQUIRE(RunAsCompany<Commands::AssetOfferRespond>(1, offer, ShareOfferAction::Accept, Money{INT64_MAX}).Succeeded());
	CHECK(_share_state.asset_offers.empty());
	CHECK(GetTileOwner(w.Tile(16)) == CompanyID(1));
	CHECK(GetTileOwner(w.Tile(10)) == CompanyID(0));
	/* The command functions take the money of the caller only when the game runs them, not here. */
	CHECK(w[0]->money - seller >= 0);
	CHECK(buyer - w[1]->money >= 0);
}

TEST_CASE("Asset transfer - refusals", "[shares][assets]")
{
	AssetTestWorld w(3);
	AssetTransferPlan plan;

	/* Another holder of shares of the giver would lose part of what leaves. */
	REQUIRE(w[0]->shares.Move(CompanyID(0), CompanyID(2), 5000));
	CHECK(PlanAssetTransfer(plan, CompanyID(0), CompanyID(1), 0, RailArea(5, 9)).GetErrorMessage() == STR_ERROR_ASSET_OTHER_SHAREHOLDERS);
	CHECK_FALSE(plan.tiles.empty());
	REQUIRE(w[0]->shares.Move(CompanyID(2), CompanyID(0), 5000));

	/* A price above what the buyer has. */
	CHECK(PlanAssetTransfer(plan, CompanyID(0), CompanyID(1), 100000000, RailArea(5, 9)).GetErrorMessage() == STR_ERROR_ASSET_BUYER_FUNDS);

	/* Joining track which was closed to each other, with trains on both sides, could end in a collision. */
	for (uint x = 22; x <= 24; x++) MakeRailNormal(w.Tile(x), CompanyID(1), TRACK_BIT_X, RailType(0));
	MakeRailNormal(w.Tile(21), CompanyID(0), TRACK_BIT_X, RailType(0));
	w.AddTrain(0, 18);
	w.AddTrain(1, 23);
	CHECK(PlanAssetTransfer(plan, CompanyID(0), CompanyID(1), 0, RailArea(15, 21)).GetErrorMessage() == STR_ERROR_ASSET_TRAINS_COULD_COLLIDE);
}

TEST_CASE("Asset transfer - a company which is merged or removed", "[shares][assets]")
{
	AssetTestWorld w(3);
	AddInfraAgreement(CompanyID(1), CompanyID(2), 1U << to_underlying(VehicleType::Train));
	ChangeOwnershipOfCompanyItems(CompanyID(1), INVALID_OWNER);
	CHECK(_share_state.agreements.empty());
}

namespace {

/** Prices and a road below the railway, so that property is worth something. */
struct AssetPrices {
	static constexpr uint ROAD_Y = 12;

	AutoRestoreBackup<Prices> prices{_price, _price};

	AssetPrices()
	{
		ResetRailTypes();
		ResetRoadTypes();
		_price[Price::BuildRail] = 100;
		_price[Price::BuildRoad] = 100;
		_price[Price::BuildStationRail] = 200;
		_price[Price::BuildDepotTrain] = 600;
		for (uint x = 5; x <= 14; x++) {
			MakeRoadNormal(TileXY(x, ROAD_Y), ROAD_X, ROADTYPE_ROAD, INVALID_ROADTYPE, TownID(0), CompanyID(0), OWNER_NONE);
		}
	}

	static AssetSelection Road()
	{
		AssetSelection s;
		s.Land(AssetDepartment::Road).mode = AssetSelectMode::All;
		return s;
	}
};

} // namespace

TEST_CASE("Asset transfer - drive-through stop and surface have independent owners and debts", "[shares][assets]")
{
	AssetTestWorld w;
	AssetPrices prices;
	w.MakeSubsidiary(1);
	const CompanyID a(0), b(1);
	const TileIndex tile = w.Tile(25);
	Station *st = Station::Create(tile);
	st->owner = a;
	st->facilities.Set(StationFacility::BusStop);
	st->bus_stops = RoadStop::Create(tile);
	MakeDriveThroughRoadStop(tile, a, a, OWNER_NONE, st->index, StationType::Bus, ROADTYPE_ROAD, INVALID_ROADTYPE, Axis::X);
	w[0]->infrastructure.station++;
	w[0]->infrastructure.road[ROADTYPE_ROAD] = 2;
	_price[Price::BuildRoad] = 10000;
	_price[Price::BuildStationBus] = 30000;

	for (bool stop : {true, false}) {
		DYNAMIC_SECTION("Transfer " << (stop ? "the stop" : "the road")) {
			AssetSelection s;
			s.Land(stop ? AssetDepartment::Stops : AssetDepartment::Road) = {AssetSelectMode::Some, {{tile, tile, false}}};
			AssetTransferPlan plan;
			REQUIRE(PlanAssetTransfer(plan, a, b, 0, s).Succeeded());
			REQUIRE(plan.tiles.size() == 1);
			CHECK(plan.tiles.at(tile) == (stop ? ASSET_PART_TILE : ASSET_PART_ROAD));
			CHECK(plan.value == (stop ? 30000 : 20000));
			const Money before = GetShareBalance(w[0], 0);
			REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, b, Money{0}, Money{0}, s).Succeeded());
			CHECK(st->owner == (stop ? b : a));
			CHECK(GetTileOwner(tile) == st->owner);
			CHECK(GetRoadOwner(tile, RoadTramType::Road) == (stop ? a : b));
			CHECK(w[0]->infrastructure.station == (stop ? 3 : 4));
			CHECK(w[1]->infrastructure.station == (stop ? 1 : 0));
			CHECK(w[0]->infrastructure.road[ROADTYPE_ROAD] == (stop ? 2 : 0));
			CHECK(w[1]->infrastructure.road[ROADTYPE_ROAD] == (stop ? 0 : 2));
			CHECK(GetShareBalance(w[0], 0) == before - plan.value);
			CHECK(GetShareBalance(w[1], 0) == w[1]->money + plan.value);
			REQUIRE(_share_state.asset_receipts.size() == 1);
			CHECK(_share_state.asset_receipts.front().amount == plan.value);
			w[0]->money = 0;
			w[0]->current_loan = 100000;
			PursueBankruptDebt(w[0], 0);
			CHECK(w[1]->current_loan == plan.value);
		}
	}

	SECTION("an old stored offer still gives the station and the road together") {
		/* Six land modes, then five vehicle modes. Only roads were selected. */
		std::vector<uint8_t> old{0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0};
		AssetSelection stored;
		DeserialisationBuffer buffer(old.data(), old.size());
		REQUIRE(stored.Deserialise(buffer, {}));
		REQUIRE_FALSE(buffer.error);
		AssetTransferPlan plan;
		REQUIRE(PlanAssetTransfer(plan, a, b, 0, stored).Succeeded());
		CHECK(plan.tiles.at(tile) == (ASSET_PART_TILE | ASSET_PART_ROAD));
		AssetSelection both = AssetPrices::Road();
		both.Land(AssetDepartment::Stops).mode = AssetSelectMode::All;
		AssetTransferPlan current;
		REQUIRE(PlanAssetTransfer(current, a, b, 0, both).Succeeded());
		CHECK(current.signature == plan.signature);
	}
}

TEST_CASE("Asset transfer - bay roads stay with the stop and trams decide mixed stations", "[shares][assets]")
{
	AssetTestWorld w;
	AssetPrices prices;
	const CompanyID a(0), b(1);
	const TileIndex bay = w.Tile(25), tram = w.Tile(26);
	Station *st = Station::Create(bay);
	st->owner = a;
	st->facilities.Set(StationFacility::TruckStop);
	st->truck_stops = RoadStop::Create(bay);
	MakeRoadStop(bay, a, st->index, RoadStopType::Truck, ROADTYPE_ROAD, INVALID_ROADTYPE, DiagDirection::NE);
	w[0]->infrastructure.station++;
	w[0]->infrastructure.road[ROADTYPE_ROAD] = 2;
	AssetSelection stops;
	stops.Land(AssetDepartment::Stops).mode = AssetSelectMode::All;
	AssetTransferPlan plan;
	REQUIRE(PlanAssetTransfer(plan, a, b, 0, AssetPrices::Road()).Succeeded());
	CHECK_FALSE(plan.tiles.contains(bay));

	SECTION("a stop-only offer moves the entire bay") {
		_price[Price::BuildStationTruck] = 400;
		REQUIRE(PlanAssetTransfer(plan, a, b, 0, stops).Succeeded());
		CHECK(plan.value == 600);
		REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, b, Money{0}, Money{0}, stops).Succeeded());
		REQUIRE(_share_state.asset_offers.size() == 1);
		REQUIRE(RunAsCompany<Commands::AssetOfferRespond>(1, _share_state.asset_offers.front().id, ShareOfferAction::Accept, Money{INT64_MAX}).Succeeded());
		CHECK(st->owner == b);
		CHECK(GetTileOwner(bay) == b);
		CHECK(GetRoadOwner(bay, RoadTramType::Road) == b);
		CHECK(w[1]->infrastructure.road[ROADTYPE_ROAD] == 2);
	}

	SECTION("a tram stop outranks the bay but the public road remains separate") {
		st->truck_stops->next = RoadStop::Create(tram);
		MakeDriveThroughRoadStop(tram, a, a, a, st->index, StationType::Truck, ROADTYPE_ROAD, ROADTYPE_TRAM, Axis::X);
		CHECK(GetAssetStationDepartment(st->index) == AssetDepartment::Tram);
		CHECK(PlanAssetTransfer(plan, a, b, 0, stops).Failed());
		CHECK(plan.tiles.empty());
		AssetSelection trams;
		trams.Land(AssetDepartment::Tram).mode = AssetSelectMode::All;
		REQUIRE(PlanAssetTransfer(plan, a, b, 0, trams).Succeeded());
		CHECK(plan.tiles.at(tram) == (ASSET_PART_TILE | ASSET_PART_TRAM));
		CHECK((plan.tiles.at(bay) & ASSET_PART_ROAD) != 0);
		st->facilities.Set(StationFacility::Dock);
		CHECK(GetAssetStationDepartment(st->index) == AssetDepartment::Water);
	}
}

TEST_CASE("Asset transfer - the price of a share counts what can be moved", "[shares][assets]")
{
	AssetTestWorld w;
	AssetPrices prices;
	w.MakeSubsidiary(1);
	const CompanyID sub(1);

	AssetSelection everything = AssetPrices::Road();
	everything.Land(AssetDepartment::Rail).mode = AssetSelectMode::All;
	AssetTransferPlan plan;
	REQUIRE(PlanAssetTransfer(plan, CompanyID(0), sub, 0, everything).Succeeded());
	REQUIRE(plan.infrastructure_value > 0);
	CHECK(GetShareBalance(w[0], w[0]->dividend_paid) == w[0]->money + plan.infrastructure_value);

	/* Parent and subsidiary together are worth as much after the move as before. */
	const Money before = GetShareValuation(w[0]);
	REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, sub, Money{0}, Money{0}, everything).Succeeded());
	CHECK(GetShareBalance(w[1], w[1]->dividend_paid) == w[1]->money + plan.infrastructure_value);
	CHECK(GetShareBalance(w[0], w[0]->dividend_paid) == w[0]->money);
	CHECK(GetShareValuation(w[0]) == before);
}

TEST_CASE("Asset transfer - stations and roads do not leave a company cheaply", "[shares][assets]")
{
	for (bool road : {false, true}) {
		for (bool through_subsidiary : {false, true}) {
			AssetTestWorld w(3);
			AssetPrices prices;
			/* Only the station, or only the road. */
			const AssetSelection selection = road ? AssetPrices::Road() : RailArea(5, 7);
			constexpr uint32_t MARKET = 3333;
			/* Two thirds of the first company are its own, the stock market holds the rest. */
			REQUIRE(w[0]->shares.Move(CompanyID(0), SHARE_HOLDER_MARKET, MARKET));

			const Money of_market = GetShareHoldingValue(w[0], MARKET);
			const Money cash = _share_state.market_cash;
			if (through_subsidiary) {
				/* Move the property to a subsidiary, which needs no payment, and give the subsidiary away. */
				w.MakeSubsidiary(2);
				const Money with_subsidiary = GetShareHoldingValue(w[0], MARKET);
				REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, CompanyID(2), Money{0}, Money{0}, selection).Succeeded());
				CHECK(_share_state.market_cash == cash);
				CHECK(GetShareHoldingValue(w[0], MARKET) == with_subsidiary);

				REQUIRE(RunAsCompany<Commands::ShareOfferCreate>(0, CompanyID(1), CompanyID(2), w[2]->shares.Issued(), Money{0}).Succeeded());
				const ShareOfferID id = _share_state.offers.back().id;
				RunAsCompany<Commands::ShareOfferRespond>(2, id, ShareOfferAction::Approve, Money{INT64_MAX});
				REQUIRE(RunAsCompany<Commands::ShareOfferRespond>(1, id, ShareOfferAction::Accept, Money{INT64_MAX}).Succeeded());
				/* The market gets its part of everything the subsidiary is worth, the property included. */
				CHECK(GetShareHoldingValue(w[0], MARKET) + (_share_state.market_cash - cash) >= with_subsidiary - 2);
				CHECK(_share_state.market_cash - cash >= Money{(1000000 + (road ? 2000 : 900)) * int64_t{MARKET} / (10000 - MARKET)});
				continue;
			}

			AssetTransferPlan plan;
			REQUIRE(PlanAssetTransfer(plan, CompanyID(0), CompanyID(1), 0, selection).Succeeded());
			REQUIRE(plan.value > 0);
			const Money money = w[0]->money;
			REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, CompanyID(1), Money{0}, Money{0}, selection).Succeeded());
			REQUIRE(_share_state.asset_offers.size() == 1);
			REQUIRE(RunAsCompany<Commands::AssetOfferRespond>(1, _share_state.asset_offers[0].id, ShareOfferAction::Accept, Money{INT64_MAX}).Succeeded());

			const Money paid = _share_state.market_cash - cash;
			CHECK(paid > 0);
			CHECK(money - w[0]->money == paid);
			/* What the market has in the company and got from it is what it had before, but for rounding. */
			CHECK(GetShareHoldingValue(w[0], MARKET) + paid >= of_market - 2);
		}
	}
}

namespace {

/** Loans and prices in the sizes of the steps in which loans are taken. */
struct DebtPrices {
	AutoRestoreBackup<Prices> prices{_price, _price};
	AutoRestoreBackup<Money> max_loan{_economy.max_loan, Money{10000000}};

	DebtPrices()
	{
		ResetRailTypes();
		ResetRoadTypes();
		_price[Price::BuildRail] = 100000;
		_price[Price::ClearRail] = -100000;
		_price[Price::BuildStationRail] = 100000;
		_price[Price::BuildDepotTrain] = 100000;
	}
};

/** What happens to a bankrupt company. The command also reports it in the news, which needs a language. */
void Bankrupt(uint company, Money paid = 0)
{
	PursueBankruptDebt(Company::Get(CompanyID(company)), paid);
	RemoveCompanyFromShares(CompanyID(company), INVALID_OWNER);
}

} // namespace

TEST_CASE("Asset transfer - a loan goes along", "[shares][assets]")
{
	AssetTestWorld w(3);
	DebtPrices prices;
	w.MakeSubsidiary(1);
	const CompanyID sub(1);
	w[0]->current_loan = 500000;
	w[1]->money = 0;

	AssetTransferPlan plan;
	/* Only what the giver has borrowed, in steps. */
	CHECK(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(8, 14), 600000).GetErrorMessage() == STR_ERROR_ASSET_DEBT);
	CHECK(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(8, 14), 5000).GetErrorMessage() == STR_ERROR_ASSET_DEBT);
	/* The receiver has no money, and the track it gets gives back less than the loan. */
	CHECK(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(8, 9), 500000).GetErrorMessage() == STR_ERROR_ASSET_RECEIVER_IN_DEBT);
	/* Nor may it end up above its limit. */
	w[1]->max_loan = 100000;
	CHECK(PlanAssetTransfer(plan, CompanyID(0), sub, 0, RailArea(8, 14), 200000).GetErrorMessage() == STR_ERROR_ASSET_DEBT_LIMIT);
	w[1]->max_loan = COMPANY_MAX_LOAN_DEFAULT;

	REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, sub, Money{0}, Money{200000}, RailArea(8, 14)).Succeeded());
	CHECK(w[0]->current_loan == 300000);
	CHECK(w[1]->current_loan == 200000);
}

TEST_CASE("Asset transfer - a loan which goes along lowers what the property is worth", "[shares][assets]")
{
	AssetTestWorld w(3);
	DebtPrices prices;
	constexpr uint32_t MARKET = 3333;
	w[0]->current_loan = 500000;
	REQUIRE(w[0]->shares.Move(CompanyID(0), SHARE_HOLDER_MARKET, MARKET));

	AssetTransferPlan without, with;
	REQUIRE(PlanAssetTransfer(without, CompanyID(0), CompanyID(1), 0, RailArea(8, 14)).Succeeded());
	REQUIRE(PlanAssetTransfer(with, CompanyID(0), CompanyID(1), 0, RailArea(8, 14), 100000).Succeeded());
	CHECK(with.value == without.value);
	CHECK(without.giver_payment - with.giver_payment >= Money{100000 * int64_t{MARKET} / (10000 - MARKET) - 2});
	/* More loan than the property is worth is paid for by the market of the receiver, not the other way round. */
	CHECK(with.receiver_payment == 0);
}

TEST_CASE("Asset transfer - the debt of a bankrupt company goes to those which got its property", "[shares][assets]")
{
	AssetTestWorld w(4);
	const CompanyID a(0), b(1), c(2), d(3);
	DebtPrices prices;

	SECTION("in proportion and up to what each got") {
		NoteAssetReceipt(a, b, 300000);
		NoteAssetReceipt(a, c, 100000);
		w[0]->money = 0;
		w[0]->current_loan = 200000;
		Bankrupt(0);
		CHECK(w[1]->current_loan == 150000);
		CHECK(w[2]->current_loan == 50000);
		CHECK(w[3]->current_loan == 0);
		CHECK(_share_state.asset_receipts.empty());
	}

	SECTION("what is given back is no gain any more") {
		NoteAssetReceipt(a, b, 300000);
		_share_state.asset_receipts[0].date -= 10;
		NoteAssetReceipt(a, b, 100000);
		REQUIRE(_share_state.asset_receipts.size() == 2);

		/* The oldest is used up first. */
		NoteAssetReceipt(b, a, 350000);
		REQUIRE(_share_state.asset_receipts.size() == 1);
		CHECK(_share_state.asset_receipts[0].receiver == b);
		CHECK(_share_state.asset_receipts[0].amount == 50000);

		/* Only what is more than what was got counts the other way. */
		NoteAssetReceipt(b, a, 80000);
		REQUIRE(_share_state.asset_receipts.size() == 1);
		CHECK(_share_state.asset_receipts[0].giver == b);
		CHECK(_share_state.asset_receipts[0].receiver == a);
		CHECK(_share_state.asset_receipts[0].amount == 30000);

		w[0]->money = 0;
		w[0]->current_loan = 200000;
		Bankrupt(0);
		CHECK(w[1]->current_loan == 0);
	}

	SECTION("property which is handed back by an offer clears what was got") {
		w.MakeSubsidiary(1);
		w[0]->current_loan = 500000;
		REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, b, Money{0}, Money{100000}, RailArea(8, 14)).Succeeded());
		REQUIRE(_share_state.asset_receipts.size() == 1);

		/* The loan goes back with the property. */
		REQUIRE(RunAsCompany<Commands::AssetTransfer>(1, a, Money{0}, Money{100000}, RailArea(8, 14)).Succeeded());
		REQUIRE(_share_state.asset_offers.size() == 1);
		REQUIRE(RunAsCompany<Commands::AssetOfferRespond>(0, _share_state.asset_offers[0].id, ShareOfferAction::Accept, Money{INT64_MAX}).Succeeded());
		CHECK(w[0]->current_loan == 500000);
		CHECK(w[1]->current_loan == 0);
		CHECK(_share_state.asset_receipts.empty());
	}

	SECTION("never more than they got") {
		NoteAssetReceipt(a, b, 30000);
		w[0]->money = 0;
		w[0]->current_loan = 200000;
		Bankrupt(0);
		CHECK(w[1]->current_loan == 30000);
	}

	SECTION("not from those which got nothing, and not from a parent") {
		w.MakeSubsidiary(1);
		NoteAssetReceipt(a, b, 300000);
		w[1]->money = 0;
		w[1]->current_loan = 200000;
		Bankrupt(1);
		CHECK(w[0]->current_loan == 0);
	}

	SECTION("money which is sent does not count, not even to a subsidiary") {
		w.MakeSubsidiary(1);
		REQUIRE(RunAsCompany<Commands::GiveMoney>(0, Money{100000}, b).Succeeded());
		CHECK(_share_state.asset_receipts.empty());
	}

	SECTION("not after five years") {
		NoteAssetReceipt(a, b, 300000);
		_share_state.asset_receipts[0].date -= 5 * 365 + 2;
		w[0]->money = 0;
		w[0]->current_loan = 200000;
		Bankrupt(0);
		CHECK(w[1]->current_loan == 0);
	}

	SECTION("on along the chain, once") {
		NoteAssetReceipt(a, b, 300000);
		NoteAssetReceipt(b, c, 250000);
		/* The company in the middle goes first: what it passed on answers for what it got. */
		w[1]->money = 0;
		w[1]->current_loan = 100000;
		Bankrupt(1);
		CHECK(w[2]->current_loan == 100000);
		/* 150000 of what was passed on is left to answer for the first one. */
		w[0]->money = 0;
		w[0]->current_loan = 400000;
		Bankrupt(0);
		CHECK(w[2]->current_loan == 250000);
		CHECK(w[3]->current_loan == 0);
	}

	SECTION("with a merger the successor answers") {
		NoteAssetReceipt(a, b, 300000);
		RemoveCompanyFromShares(b, d);
		REQUIRE(_share_state.asset_receipts.size() == 1);
		CHECK(_share_state.asset_receipts[0].receiver == d);
	}

	SECTION("removal for other reasons pursues nobody") {
		NoteAssetReceipt(a, b, 300000);
		w[0]->money = 0;
		w[0]->current_loan = 200000;
		RemoveCompanyFromShares(a, INVALID_OWNER);
		CHECK(w[1]->current_loan == 0);
		CHECK(_share_state.asset_receipts.empty());
	}

	SECTION("a buyer leaves only what the price does not cover") {
		NoteAssetReceipt(a, b, 300000);
		w[0]->money = 0;
		w[0]->current_loan = 200000;
		PursueBankruptDebt(w[0], 50000);
		CHECK(w[1]->current_loan == 150000);
		CHECK(w[2]->current_loan == 0);
	}

	SECTION("a transfer notes what the receiver got") {
		w.MakeSubsidiary(1);
		w[0]->current_loan = 500000;
		REQUIRE(RunAsCompany<Commands::AssetTransfer>(0, b, Money{0}, Money{100000}, RailArea(8, 14)).Succeeded());
		REQUIRE(_share_state.asset_receipts.size() == 1);
		const Money got = _share_state.asset_receipts[0].amount;
		CHECK(_share_state.asset_receipts[0].giver == a);
		CHECK(_share_state.asset_receipts[0].receiver == b);
		AssetTransferPlan plan;
		REQUIRE(PlanAssetTransfer(plan, b, a, 0, RailArea(8, 14)).Succeeded());
		CHECK(got == plan.value - 100000);
	}
}

/* The other tests set up the figures they need. Companies in a game have all kinds of them at once, so go through random
 * ones: losses, debts, deals between companies which hold each other, months passing and companies going away. */
TEST_CASE("Shares - random operations with months and removals keep the books sound", "[shares][assets]")
{
	static constexpr uint COMPANIES = 8;
	/* How often each kind of operation went through, or the test could pass without ever doing anything. */
	std::array<uint, 14> done{};
	uint allots = 0; // New shares for a company itself or for its parent.
	for (uint seed = 0; seed < 12; seed++) {
	CAPTURE(seed);
	AssetTestWorld w(COMPANIES);
	DebtPrices prices;
	std::mt19937 random(seed);
	auto below = [&](uint32_t n) { return static_cast<uint32_t>(random() % n); };
	auto amount = [&](int64_t limit) { return Money{static_cast<int64_t>(random() % static_cast<uint64_t>(limit))}; };

	/* Removing a company removes its stations, which looks at the area they cover. */
	w.station->train_station = TileArea(w.Tile(5), 3, 1);
	/* By number: removing a company may also delete trains of others which are on its track. */
	std::vector<VehicleID> trains;
	for (uint x = 8; x <= 20; x += 3) {
		Train *t = w.AddTrain(0, x);
		/* Removing a company follows the track from where its trains are, which takes a direction along the line. */
		t->direction = Direction::NE;
		trains.push_back(t->index);
	}

	for (uint step = 0; step < 600; step++) {
		CAPTURE(step);
		std::vector<CompanyID> ids;
		for (const Company *c : Company::Iterate()) ids.push_back(c->index);
		auto any = [&]() { return ids[below(static_cast<uint32_t>(ids.size()))]; };

		Company *c = Company::Get(any());
		switch (below(6)) {
			case 0:
				c->share_history.assign(below(SHARE_HISTORY_MONTHS + 1), ShareMonth{});
				for (ShareMonth &month : c->share_history) month = ShareMonth{amount(1000000), -amount(1000000), amount(10000000)};
				break;
			case 1:
				c->old_economy[0].income = amount(3000000);
				c->old_economy[0].expenses = -amount(3000000);
				c->num_valid_stat_ent = 1;
				break;
			case 2: c->money = amount(100000000) - (below(4) == 0 ? amount(50000000) : Money{0}); break;
			case 3: c->current_loan = below(3) == 0 ? amount(30) * 10000 : Money{0}; break;
			case 4: _share_state.market_cash = amount(1000000000); break;
			default: break;
		}
		for (VehicleID id : trains) {
			Train *t = Train::GetIfValid(id);
			if (below(8) == 0 && t != nullptr) t->profit_last_year = amount(100000) << 8;
		}

		/* Act as one company, towards another one. */
		const uint32_t actor = any().base();
		const CompanyID other = any();
		const CompanyID third = any();
		const uint32_t shares = below(4) == 0 ? below(20000) + 1 : (below(10) + 1) * 500;
		const Money price = amount(below(2) == 0 ? 1000 : 10000000);
		const Money high{INT64_MAX};
		auto land = [&]() {
			const uint from = 5 + below(16);
			AssetSelection selection = RailArea(from, from + below(22 - from));
			if (below(2) == 0) selection.vehicles[to_underlying(AssetDepartment::Rail)].mode = AssetSelectMode::All;
			return selection;
		};

		const uint kind = below(14);
		/* Only new shares change how many there are. */
		std::map<CompanyID, uint64_t> issued_before;
		for (const Company *x : Company::Iterate()) issued_before[x->index] = x->shares.Issued();
		auto note = [&](const CommandCost &res) { if (res.Succeeded()) done[kind]++; };
		switch (kind) {
			case 0: note(RunAsCompany<Commands::SharePublish>(actor, below(4) == 0 ? 0 : shares, Money{0})); break;
			case 1: {
				const bool buy = below(2) == 0;
				note(RunAsCompany<Commands::ShareMarketTrade>(actor, other, buy, shares, buy ? high : Money{0}));
				break;
			}
			case 2: note(RunAsCompany<Commands::ShareOfferCreate>(actor, other, below(2) == 0 ? CompanyID(actor) : third, shares, price)); break;
			case 3:
				if (!_share_state.offers.empty()) {
					const ShareOffer offer = _share_state.offers[below(static_cast<uint32_t>(_share_state.offers.size()))];
					const CompanyID parent = GetParentCompany(offer.seller);
					if (parent != CompanyID::Invalid()) RunAsCompany<Commands::ShareOfferRespond>(parent.base(), offer.id, ShareOfferAction::Approve, high);
					note(RunAsCompany<Commands::ShareOfferRespond>(offer.buyer.base(), offer.id, ShareOfferAction::Accept, high));
				}
				break;
			case 4: note(RunAsCompany<Commands::ShareTenderCreate>(actor, other, price + 1, below(3) == 0)); break;
			case 5:
				if (!_share_state.tenders.empty()) {
					const ShareTender tender = _share_state.tenders[below(static_cast<uint32_t>(_share_state.tenders.size()))];
					/* Only holders can accept, so find one. */
					CompanyID holder = CompanyID(actor);
					uint32_t held = 0;
					for (const ShareHolding &h : Company::Get(tender.target)->shares.Holdings()) {
						if (h.holder == SHARE_HOLDER_MARKET || h.holder == tender.offerer) continue;
						holder = h.holder;
						held = h.shares;
					}
					if (held != 0) note(RunAsCompany<Commands::ShareTenderRespond>(holder.base(), tender.id, ShareTenderAction::Accept, std::min(shares, held)));
				}
				break;
			case 6: note(RunAsCompany<Commands::ShareSetDividend>(actor, static_cast<uint8_t>(below(101)))); break;
			case 7: {
				/* Only public companies can issue shares. */
				CompanyID issuer = CompanyID(actor);
				for (const Company *x : Company::Iterate()) {
					if (x->shares_public && (below(2) == 0 || !Company::Get(issuer)->shares_public)) issuer = x->index;
				}
				const CompanyID parent = GetParentCompany(issuer);
				const uint32_t issue = (below(4) + 1) * 100;
				if (parent != CompanyID::Invalid()) RunAsCompany<Commands::ShareIssueApprove>(parent.base(), issuer, issue);
				const CommandCost issued = RunAsCompany<Commands::ShareIssue>(issuer.base(), issue, Money{0});
				if (issued.Succeeded()) issued_before[issuer] += issue;
				note(issued);
				/* New shares for the company itself, or for its parent. */
				const CompanyID allotted = other;
				const CompanyID owner = GetParentCompany(allotted);
				if (owner != CompanyID::Invalid()) RunAsCompany<Commands::ShareIssueApprove>(owner.base(), allotted, issue);
				const CommandCost allot = RunAsCompany<Commands::ShareAllot>((owner != CompanyID::Invalid() && below(2) == 0 ? owner : allotted).base(), allotted, issue, high);
				if (allot.Succeeded()) {
					allots++;
					issued_before[allotted] += issue;
				}
				note(allot);
				break;
			}
			case 8: {
				RunAsCompany<Commands::ShareMoneyRequest>(actor, other, price);
				if (!_share_state.money_requests.empty()) {
					const ShareOfferID id = _share_state.money_requests.back().id;
					for (CompanyID voter : ids) note(RunAsCompany<Commands::ShareMoneyApprove>(voter.base(), id));
				}
				break;
			}
			case 9:
			case 10:
				/* The land only moves between companies of one group at once, so make sure there is one. */
				if (below(3) == 0 && other != CompanyID(actor) && Company::Get(other)->shares.Get(other) == Company::Get(other)->shares.Issued()) {
					w.companies[other.base()]->shares.Move(other, CompanyID(actor), Company::Get(other)->shares.Issued());
				}
				note(RunAsCompany<Commands::AssetTransfer>(actor, other, below(2) == 0 ? Money{0} : price, Money{0}, land()));
				break;
			case 11:
				if (!_share_state.asset_offers.empty()) {
					const AssetOffer &offer = _share_state.asset_offers[below(static_cast<uint32_t>(_share_state.asset_offers.size()))];
					note(RunAsCompany<Commands::AssetOfferRespond>(offer.buyer.base(), offer.id, ShareOfferAction::Accept, high));
				}
				break;
			case 12:
				_current_company = OWNER_NONE;
				RecordShareMonths();
				SharesMonthlyLoop();
				if (below(3) == 0) PayShareDividends();
				done[kind]++;
				break;
			case 13: {
				/* A company goes bankrupt or is merged into another one, and a new one takes its number. */
				if (below(4) != 0) break;
				const CompanyID gone = any();
				const CompanyID heir = below(2) == 0 ? any() : INVALID_OWNER;
				if (gone == CompanyID(0) || gone == heir) break;
				_current_company = OWNER_NONE;
				if (heir == INVALID_OWNER) PursueBankruptDebt(Company::Get(gone), 0);
				ChangeOwnershipOfCompanyItems(gone, heir);
				delete Company::Get(gone);
				Company *fresh = Company::CreateAtIndex(gone);
				fresh->money = 1000000;
				fresh->name = "Company";
				fresh->president_name = "President";
				w.companies[gone.base()] = fresh;
				issued_before.erase(gone);
				done[kind]++;
				break;
			}
		}

		CAPTURE(kind);
		for (const Company *company : Company::Iterate()) {
			CAPTURE(company->index);
			uint64_t held = 0;
			for (const ShareHolding &h : company->shares.Holdings()) {
				held += h.shares;
				REQUIRE((h.holder == SHARE_HOLDER_MARKET || Company::IsValidID(h.holder)));
			}
			REQUIRE(held == company->shares.Issued());
			if (issued_before.contains(company->index)) REQUIRE(company->shares.Issued() == issued_before[company->index]);
			REQUIRE(company->current_loan >= 0);
			for (const ShareMonth &month : company->share_history) {
				REQUIRE(month.income >= 0);
				REQUIRE(month.expenses <= 0);
			}
			/* Every price can be worked out. */
			REQUIRE(GetShareValuation(company) >= 0);
			REQUIRE(GetSharePrice(company, 100) >= 0);
			const uint32_t market = company->shares.Get(SHARE_HOLDER_MARKET);
			if (company->shares_public) REQUIRE(GetShareMinimumPrivatisationPrice(company, market) >= 0);
			if (market > 0) GetShareBuyTotal(company, any(), std::min<uint32_t>(market, shares));
		}
		REQUIRE(_share_state.market_cash >= 0);
	}
	}
	/* Every other kind has its own number, only the two cases of a transfer share one. */
	for (uint kind : {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13}) {
		CAPTURE(kind);
		CHECK(done[kind] + (kind == 10 ? done[9] : 0) > 0);
	}
	CHECK(allots > 0);
}
