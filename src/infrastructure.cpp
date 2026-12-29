/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file infrastructure.cpp Implementation of infrastructure sharing */

#include "stdafx.h"
#include "infrastructure_func.h"
#include "train.h"
#include "aircraft.h"
#include "error.h"
#include "vehicle_func.h"
#include "station_base.h"
#include "depot_base.h"
#include "pbs.h"
#include "signal_func.h"
#include "window_func.h"
#include "gui.h"
#include "pathfinder/yapf/yapf_cache.h"
#include "company_base.h"
#include "string_func.h"
#include "scope_info.h"
#include "order_dest_func.h"
#include "strings_func.h"
#include "scope.h"
#include "share_base.h"

#include "table/strings.h"

std::array<std::array<uint8_t, MAX_COMPANIES>, MAX_COMPANIES> _infra_agreement_types{};
std::array<uint8_t, MAX_COMPANIES> _infra_signal_group = []() {
	std::array<uint8_t, MAX_COMPANIES> groups{};
	for (uint i = 0; i < MAX_COMPANIES; i++) groups[i] = static_cast<uint8_t>(i);
	return groups;
}();

/** Fill the lookup tables from the agreements in the share state. */
void RebuildInfraAgreements()
{
	for (auto &row : _infra_agreement_types) row.fill(0);
	for (uint i = 0; i < MAX_COMPANIES; i++) _infra_signal_group[i] = static_cast<uint8_t>(i);

	for (const InfraAgreement &a : _share_state.agreements) {
		if (a.first.base() >= MAX_COMPANIES || a.second.base() >= MAX_COMPANIES) continue;
		_infra_agreement_types[a.first.base()][a.second.base()] |= a.types;
		_infra_agreement_types[a.second.base()][a.first.base()] |= a.types;

		if (!HasBit(a.types, to_underlying(VehicleType::Train))) continue;
		const uint8_t keep = _infra_signal_group[a.first.base()];
		const uint8_t drop = _infra_signal_group[a.second.base()];
		for (uint8_t &group : _infra_signal_group) {
			if (group == drop) group = keep;
		}
	}
}

/** Add an agreement to the list without rebuilding the tables. */
static void MergeInfraAgreement(std::vector<InfraAgreement> &list, CompanyID a, CompanyID b, uint8_t types)
{
	if (a == b || types == 0) return;
	if (b < a) std::swap(a, b);
	for (InfraAgreement &existing : list) {
		if (existing.first == a && existing.second == b) {
			existing.types |= types;
			return;
		}
	}
	list.push_back({a, b, types});
}

/**
 * Let two companies use each other's infrastructure.
 * @param a First company.
 * @param b Second company.
 * @param types Vehicle types as bits, added to those agreed before.
 */
void AddInfraAgreement(CompanyID a, CompanyID b, uint8_t types)
{
	MergeInfraAgreement(_share_state.agreements, a, b, types);
	RebuildInfraAgreements();
}

/** Forget the agreements of a company. */
void RemoveInfraAgreements(CompanyID company)
{
	if (std::erase_if(_share_state.agreements, [&](const InfraAgreement &a) { return a.first == company || a.second == company; }) != 0) {
		RebuildInfraAgreements();
	}
}

/**
 * Hand the agreements of a company to the company which takes it over.
 * @param from The company which disappears.
 * @param to The company which gets its property.
 */
void InheritInfraAgreements(CompanyID from, CompanyID to)
{
	std::vector<InfraAgreement> result;
	for (InfraAgreement a : _share_state.agreements) {
		if (a.first == from) a.first = to;
		if (a.second == from) a.second = to;
		MergeInfraAgreement(result, a.first, a.second, a.types);
	}
	_share_state.agreements = std::move(result);
	RebuildInfraAgreements();
}

/** Test whether a company has an agreement with anybody about one type of vehicle. */
bool HasAnyInfraAgreement(VehicleType type, CompanyID company)
{
	return std::ranges::any_of(_share_state.agreements, [&](const InfraAgreement &a) {
		return (a.first == company || a.second == company) && HasBit(a.types, to_underlying(type));
	});
}

/**
 * Helper function for transferring sharing fees
 * @param v The vehicle involved
 * @param infra_owner The owner of the infrastructure
 * @param cost Amount to transfer as money fraction (shifted 8 bits to the left)
 */
static void PaySharingFee(Vehicle *v, Owner infra_owner, Money cost)
{
	Company *c = Company::GetIfValid(v->owner);
	if (c == nullptr || !Company::IsValidID(infra_owner) || infra_owner == v->owner || cost <= 0) return;
	if (!_settings_game.economy.sharing_payment_in_debt) {
		/* Do not allow fee payment to drop (money - loan) below 0. */
		Money available = std::max<Money>(0, c->money - c->current_loan);
		cost = std::min(cost, available * 256);
		if (cost <= 0) return;
	}
	v->profit_this_year -= cost;
	SubtractMoneyFromCompanyFract(v->owner, CommandCost(ExpensesType::SharingCost, cost));
	SubtractMoneyFromCompanyFract(infra_owner, CommandCost(ExpensesType::SharingRevenue, -cost));
}

/**
 * Pay the fee for spending a single tick inside a station.
 * @param v The vehicle that is using the station.
 * @param st The station that it uses.
 */
void PayStationSharingFee(Vehicle *v, const Station *st)
{
	if (v->owner == st->owner || st->owner == OWNER_NONE || v->type == VehicleType::Train) return;
	Money cost = _settings_game.economy.sharing_fee[to_underlying(v->type)];
	PaySharingFee(v, st->owner, (cost << 8) / DAY_TICKS);
}

/**
 * Pay the daily fee for trains on foreign tracks.
 * @param v The vehicle to pay the fee for.
 */
void PayDailyTrackSharingFee(Train *v)
{
	Owner owner = GetTileOwner(v->tile);
	if (owner == v->owner) return;
	Money cost = _settings_game.economy.sharing_fee[to_underlying(VehicleType::Train)] << 8;
	/* Cost is calculated per 1000 tonnes */
	cost = (cost * v->gcache.cached_weight) / 1000;
	/* Only pay the required fraction */
	cost = (cost * v->running_ticks) / DAY_TICKS;
	if (cost != 0) PaySharingFee(v, owner, cost);
}

/**
 * Check whether a vehicle is in an allowed position.
 * @param v     The vehicle to check.
 * @param owner Owner whose infrastructure is not allowed, because the company will be removed. Ignored if INVALID_OWNER.
 * @return      True if the vehicle is completely in an allowed position.
 */
static bool VehiclePositionIsAllowed(const Vehicle *v, Owner owner = INVALID_OWNER)
{
	switch (v->type) {
		case VehicleType::Train:
			if (HasBit(Train::From(v)->subtype, GVSF_VIRTUAL)) return true;
			for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
				if (!IsValidTile(u->tile)) continue;
				if (!IsInfraTileUsageAllowed(VehicleType::Train, v->owner, u->tile) || GetTileOwner(u->tile) == owner) return false;
			}
			return true;
		case VehicleType::Road:
			for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
				if (!IsValidTile(u->tile)) continue;
				if (IsRoadDepotTile(u->tile) || IsBayRoadStopTile(u->tile)) {
					if (!IsInfraTileUsageAllowed(VehicleType::Road, v->owner, u->tile) || GetTileOwner(u->tile) == owner) return false;
				}
			}
			return true;
		case VehicleType::Ship:
			if (!IsValidTile(v->tile)) return true;
			if (IsShipDepotTile(v->tile) && v->IsStoppedInDepot()) {
				if (!IsInfraTileUsageAllowed(VehicleType::Ship, v->owner, v->tile) || GetTileOwner(v->tile) == owner) return false;
			}
			return true;
		case VehicleType::Aircraft: {
			const Aircraft *a = Aircraft::From(v);
			if (a->state != FLYING && Station::IsValidID(a->targetairport)) {
				Owner station_owner = Station::Get(a->targetairport)->owner;
				if (!IsInfraUsageAllowed(VehicleType::Aircraft, a->owner, station_owner) || station_owner == owner) return false;
			}
			return true;
		}
		default: return true;
	}
}

/**
 * Check whether an order has a destination that is allowed.
 * I.e. it refers to a station/depot/waypoint the vehicle is allowed to visit.
 * @param order The order to check
 * @param v     The vehicle this order belongs to.
 * @param owner Owner whose infrastructure is not allowed, because the company will be removed. Ignored if INVALID_OWNER.
 * @return      True if the order has an allowed destination.
 */
static bool OrderDestinationIsAllowed(const Order *order, const Vehicle *v, Owner owner = INVALID_OWNER)
{
	Owner dest_owner;
	switch (order->GetType()) {
		case OT_IMPLICIT:
		case OT_GOTO_STATION:
		case OT_GOTO_WAYPOINT:
			dest_owner = BaseStation::Get(order->GetDestination().ToStationID())->owner;
			break;
		case OT_GOTO_DEPOT:
			if ((order->GetDepotActionType() & ODATFB_NEAREST_DEPOT) != 0) return true;
			dest_owner = (v->type == VehicleType::Aircraft) ? Station::Get(order->GetDestination().ToStationID())->owner : GetTileOwner(Depot::Get(order->GetDestination().ToDepotID())->xy);
			break;
		case OT_LOADING_ADVANCE:
		case OT_LOADING:
			dest_owner = Station::Get(v->last_station_visited)->owner;
			break;
		default:
			return true;
	}
	return dest_owner != owner && IsInfraUsageAllowed(v->type, v->owner, dest_owner);
}

/**
 * Sell a vehicle, no matter where it may be.
 * @param v The vehicle to sell
 * @param give_money Do we actually need to give money to the vehicle owner?
 */
static void RemoveAndSellVehicle(Vehicle *v, bool give_money)
{
	assert(v->Previous() == nullptr);

	if (give_money) {
		/* compute total value and give that to the owner */
		Money value = 0;
		for (Vehicle *u = v->First(); u != nullptr; u = u->Next()) {
			value += u->value;
		}
		SubtractMoneyFromCompany(v->owner, CommandCost(ExpensesType::NewVehicles, -value));
	}

	/* take special measures for trains, but not when sharing is disabled or when the train is a free wagon chain */
	if ((IsInfrastructureSharingEnabled(VehicleType::Train) || HasAnyInfraAgreement(VehicleType::Train, v->owner)) &&
			v->type == VehicleType::Train && Train::From(v)->IsFrontEngine() && !Train::From(v)->IsVirtual()) {
 		DeleteVisibleTrain(Train::From(v));
	} else {
		delete v;
	}
}

void ConsoleRemoveVehicle(VehicleID id)
{
	Vehicle *v = Vehicle::GetIfValid(id);
	if (v->Previous() == nullptr) RemoveAndSellVehicle(v, false);
}

/**
 * Check all path reservations, and reserve a new path if the current path is invalid.
 */
static void FixAllReservations()
{
	/* if this function is called, we can safely assume that sharing of rails is being switched off */
	assert(!IsInfrastructureSharingEnabled(VehicleType::Train));
	for (Train *v : Train::IterateFrontOnly()) {
		if (!v->IsPrimaryVehicle() || v->vehstatus.Test(VehState::Crashed) || HasBit(v->subtype, GVSF_VIRTUAL)) continue;
		/* It might happen that the train reserved additional tracks,
		 * but FollowTrainReservation can't detect those because they are no longer reachable.
		 * detect this by first finding the end of the reservation,
		 * then switch sharing on and try again. If these two ends differ,
		 * unreserve the path, switch sharing off and try to reserve a new path */
		PBSTileInfo end_tile_info = FollowTrainReservation(v, nullptr, { FollowTrainReservationFlag::IgnoreLookahead, FollowTrainReservationFlag::OkayUnused });

		/* first do a quick test to determine whether the next tile has any reservation at all */
		TileIndex next_tile = end_tile_info.tile + TileOffsByDiagDir(TrackdirToExitdir(end_tile_info.trackdir));
		/* If the next tile doesn't have a reservation at all, the reservation surely ends here. Thus all is well */
		if (GetReservedTrackbits(next_tile) == TRACK_BIT_NONE) continue;

		/* change sharing setting temporarily */
		_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)] = true;
		PBSTileInfo end_tile_info2 = FollowTrainReservation(v, nullptr, { FollowTrainReservationFlag::IgnoreLookahead, FollowTrainReservationFlag::OkayUnused });
		/* if these two reservation ends differ, unreserve the path and try to reserve a new path */
		if (end_tile_info.tile != end_tile_info2.tile || end_tile_info.trackdir != end_tile_info2.trackdir) {
			FreeTrainTrackReservation(v);
			_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)] = false;
			TryPathReserve(v, true);
		} else {
			_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)] = false;
		}
	}
}

/**
 * Check if a sharing change is possible.
 * If vehicles are still on others' infrastructure or using others' stations,
 * The change is not possible and false is returned.
 * @param type The type of vehicle whose setting will be changed.
 * @param new_value True if sharing will become enabled.
 * @return True if the change can take place, false otherwise.
 */
bool CheckSharingChangePossible(VehicleType type, bool new_value)
{
	if (_game_mode == GameMode::Menu) return true;

	if (type != VehicleType::Aircraft) YapfNotifyTrackLayoutChange(INVALID_TILE, INVALID_TRACK);
	/* Only do something when sharing is being disabled */
	if (!_settings_game.economy.infrastructure_sharing[to_underlying(type)] || new_value) return true;

	_settings_game.economy.infrastructure_sharing[to_underlying(type)] = false;
	auto guard = scope_guard([type]() {
		_settings_game.economy.infrastructure_sharing[to_underlying(type)] = true;
	});

	StringID error_message = STR_NULL;
	for (Vehicle *v : Vehicle::IterateTypeFrontOnly(type)) {
		if (HasBit(v->subtype, GVSF_VIRTUAL)) continue;

		/* Check vehicle positiion */
		if (!VehiclePositionIsAllowed(v)) {
			error_message = STR_CONFIG_SETTING_SHARING_USED_BY_VEHICLES;
			/* Break immediately, this error message takes precedence over the others. */
			break;
		}

		/* Check current order */
		if (!OrderDestinationIsAllowed(&v->current_order, v)) {
			error_message = STR_CONFIG_SETTING_SHARING_ORDERS_TO_OTHERS;
		}

		/* Check order list */
		if (v->FirstShared() != v) continue;
		for(const Order *o : v->Orders()) {
			if (!OrderDestinationIsAllowed(o, v)) {
				error_message = STR_CONFIG_SETTING_SHARING_ORDERS_TO_OTHERS;
			}
		}
	}

	if (type == VehicleType::Train && _settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
		for (Train *v : Train::IterateFrontOnly()) {
			if (!v->IsPrimaryVehicle() || v->vehstatus.Test(VehState::Crashed) || HasBit(v->subtype, GVSF_VIRTUAL)) continue;
			/* It might happen that the train reserved additional tracks,
			 * but FollowTrainReservation can't detect those because they are no longer reachable.
			 * detect this by first finding the end of the reservation,
			 * then switch sharing on and try again. If these two ends differ,
			 * disallow changing the sharing state */
			PBSTileInfo end_tile_info = FollowTrainReservation(v, nullptr, { FollowTrainReservationFlag::IgnoreLookahead, FollowTrainReservationFlag::OkayUnused });

			/* first do a quick test to determine whether the next tile has any reservation at all */
			TileIndex next_tile = end_tile_info.tile + TileOffsByDiagDir(TrackdirToExitdir(end_tile_info.trackdir));
			/* If the next tile doesn't have a reservation at all, the reservation surely ends here. Thus all is well */
			if (GetReservedTrackbits(next_tile) == TRACK_BIT_NONE) continue;

			/* change sharing setting temporarily */
			_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)] = true;
			PBSTileInfo end_tile_info2 = FollowTrainReservation(v, nullptr, { FollowTrainReservationFlag::IgnoreLookahead, FollowTrainReservationFlag::OkayUnused });
			_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)] = false;

			/* if these two reservation ends differ, disallow changing the sharing state */
			if (end_tile_info.tile != end_tile_info2.tile || end_tile_info.trackdir != end_tile_info2.trackdir) {
				error_message = STR_CONFIG_SETTING_SHARING_USED_BY_VEHICLES;
				break;
			}
		}
	}

	if (error_message != STR_NULL) {
		ShowErrorMessage(GetEncodedString(error_message), {}, WarningLevel::Error);
		return false;
	}

	if (type == VehicleType::Train) FixAllReservations();

	return true;
}

/**
 * Handle the removal (through reset_company or bankruptcy) of a company.
 * i.e. remove all vehicles owned by that company or on its infrastructure,
 * and delete all now-invalid orders.
 * @param Owner the company to be removed.
 */
void HandleSharingCompanyDeletion(Owner owner)
{
	YapfNotifyTrackLayoutChange(INVALID_TILE, INVALID_TRACK);

	Vehicle *si_v = nullptr;
	SCOPE_INFO_FMT([&si_v], "HandleSharingCompanyDeletion: veh: {}", VehicleInfoDumper(si_v));
	for (Vehicle *v : Vehicle::IterateFrontOnly()) {
		si_v = v;
		if (!IsCompanyBuildableVehicleType(v)) continue;
		/* vehicle position */
		if (v->owner == owner || !VehiclePositionIsAllowed(v, owner)) {
			RemoveAndSellVehicle(v, v->owner != owner);
			continue;
		}
		/* current order */
		if (!OrderDestinationIsAllowed(&v->current_order, v, owner)) {
			if (v->current_order.IsAnyLoadingType()) {
				v->LeaveStation();
			} else {
				v->current_order.MakeDummy();
			}
			SetWindowDirty(WindowClass::VehicleView, v->index);
		}

		/* order list */
		if (v->FirstShared() != v) continue;

		RemoveVehicleOrdersIf(v, [&](const Order *o) {
			if (o->GetType() == OT_GOTO_DEPOT && (o->GetDepotActionType() & ODATFB_NEAREST_DEPOT) != 0) return false;
			return !OrderDestinationIsAllowed(o, v, owner);
		});
	}

	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && (IsInfrastructureSharingEnabled(VehicleType::Train) || HasAnyInfraAgreement(VehicleType::Train, owner))) {
		for (TileIndex t(0); t < Map::Size(); t++) {
			switch (GetTileType(t)) {
				case TileType::Railway:
				case TileType::Road:
				case TileType::Station:
				case TileType::TunnelBridge:
					if (GetTileOwner(t) == owner) {
						TrackBits bits = GetReservedTrackbits(t);
						if (bits != TRACK_BIT_NONE) {
							/* Vehicles of this company and vehicles physically on tiles of this company have all been removed, but this tile is still reserved.
							 * The reservation may belong to a train of another company which is still on another company's infrastructure, remove it.
							 */
							for (Track track : SetTrackBitIterator(bits)) {
								Train *v = GetTrainForReservation(t, track);
								if (v != nullptr) RemoveAndSellVehicle(v, v->owner != owner);
							}
						}
					}
					break;

				default:
					break;
			}
		}

	}
}

/**
 * Update all block signals on the map.
 * To be called after the setting for sharing of rails changes.
 * @param owner Owner whose signals to update. If INVALID_OWNER, update everything.
 */
void UpdateAllBlockSignals(Owner owner)
{
	Owner last_owner = INVALID_OWNER;
	auto check_owner = [&](Owner track_owner) -> bool {
		if (owner != INVALID_OWNER && track_owner != owner) return true;

		if (!IsOneSignalBlock(track_owner, last_owner)) {
			/* Cannot update signals of two different companies in one run,
			 * if these signal blocks are not joined */
			UpdateSignalsInBuffer();
			last_owner = track_owner;
		}
		return false;
	};
	TileIndex tile(0);
	do {
		if (IsTileType(tile, TileType::Railway) && HasSignals(tile)) {
			Owner track_owner = GetTileOwner(tile);
			if (check_owner(track_owner)) continue;
			for (Track track : SetTrackBitIterator(GetTrackBits(tile))) {
				if (IsSignalPresent(tile, SignalOnTrack(track))) AddTrackToSignalBuffer(tile, track, track_owner);
			}
		} else if (IsLevelCrossingTile(tile) && (owner == INVALID_OWNER || GetTileOwner(tile) == owner)) {
			UpdateLevelCrossing(tile);
		} else if (IsTunnelBridgeWithSignalSimulation(tile)) {
			Owner track_owner = GetTileOwner(tile);
			if (check_owner(track_owner)) continue;
			if (IsTunnelBridgeSignalSimulationExit(tile)) {
				AddSideToSignalBuffer(tile, DiagDirection::Invalid, track_owner);
			}
			if (_extra_aspects > 0 && IsTunnelBridgeSignalSimulationEntrance(tile) && GetTunnelBridgeEntranceSignalState(tile) == SignalState::Green) {
				SetTunnelBridgeEntranceSignalAspect(tile, 0);
				UpdateAspectDeferred(tile, GetTunnelBridgeEntranceTrackdir(tile));
			}
		}
	} while (++tile != Map::Size());

	UpdateSignalsInBuffer();
	FlushDeferredAspectUpdates();
}
