/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file infrastructure_func.h Functions for access to (shared) infrastructure */

#ifndef INFRASTRUCTURE_FUNC_H
#define INFRASTRUCTURE_FUNC_H

#include "vehicle_base.h"
#include "settings_type.h"
#include "command_type.h"
#include "company_func.h"
#include "tile_map.h"

void PayStationSharingFee(Vehicle *v, const Station *st);
void PayDailyTrackSharingFee(Train *v);

bool CheckSharingChangePossible(VehicleType type, bool new_value);
void HandleSharingCompanyDeletion(Owner owner);
void UpdateAllBlockSignals(Owner owner = INVALID_OWNER);

inline bool IsInfrastructureSharingEnabled(VehicleType vt)
{
	return _settings_game.economy.infrastructure_sharing[to_underlying(vt)];
}

/*
 * Agreements between two companies to use each other's infrastructure, see #InfraAgreement. These are derived from the
 * list in the share state by #RebuildInfraAgreements, and are kept as tables as the path finders ask all the time.
 */
extern std::array<std::array<uint8_t, MAX_COMPANIES>, MAX_COMPANIES> _infra_agreement_types; ///< Vehicle types as bits.
extern std::array<uint8_t, MAX_COMPANIES> _infra_signal_group; ///< Companies joined by rail agreements have the same value.

void RebuildInfraAgreements();
void AddInfraAgreement(CompanyID a, CompanyID b, uint8_t types);
void RemoveInfraAgreements(CompanyID company);
void InheritInfraAgreements(CompanyID from, CompanyID to);
bool HasAnyInfraAgreement(VehicleType type, CompanyID company);

/**
 * Test whether two companies agreed that vehicles of one type may use each other's infrastructure.
 * @param type Type of vehicle.
 * @param a First company.
 * @param b Second company.
 * @return True if there is such an agreement. False for owners which are not companies.
 */
inline bool HasInfraAgreement(VehicleType type, Owner a, Owner b)
{
	if (a.base() >= MAX_COMPANIES || b.base() >= MAX_COMPANIES || to_underlying(type) >= 8) return false;
	return HasBit(_infra_agreement_types[a.base()][b.base()], to_underlying(type));
}

/**
 * Check whether a vehicle of a given owner and type can use the infrastrucutre of a given company.
 * @param type        Type of vehicle we are talking about.
 * @param veh_owner   Owner of the vehicle in question.
 * @param infra_owner The owner of the infrastructure.
 * @return            True if infrastructure usage is allowed, false otherwise.
 */
inline bool IsInfraUsageAllowed(VehicleType type, Owner veh_owner, Owner infra_owner)
{
	return infra_owner == veh_owner || infra_owner == OWNER_NONE || IsInfrastructureSharingEnabled(type) || HasInfraAgreement(type, veh_owner, infra_owner);
}

/**
 * Check whether a vehicle of a given owner and type can use the infrastrucutre on a given tile.
 * @param type        Type of vehicle we are talking about.
 * @param veh_owner   Owner of the vehicle in question.
 * @param tile        The tile that may or may not be used.
 * @return            True if infrastructure usage is allowed, false otherwise.
 */
inline bool IsInfraTileUsageAllowed(VehicleType type, Owner veh_owner, TileIndex tile)
{
	return IsInfraUsageAllowed(type, veh_owner, GetTileOwner(tile));
}

/**
 * Is a vehicle owned by _current_company allowed to use the infrastructure of infra_owner?
 * If this is not allowed, this function provides the appropriate error message.
 * @see IsInfraUsageAllowed
 * @see CheckOwnership
 * @param type        Type of vehicle.
 * @param infra_owner Owner of the infrastructure.
 * @param tile        Tile of the infrastructure.
 * @return            CommandCost indicating success or failure.
 */
inline CommandCost CheckInfraUsageAllowed(VehicleType type, Owner infra_owner, TileIndex tile = {})
{
	if (infra_owner == OWNER_NONE || IsInfrastructureSharingEnabled(type) || HasInfraAgreement(type, _current_company, infra_owner)) return CommandCost();
	return CheckOwnership(infra_owner, tile);
}

/**
 * Check whether a given company can control this vehicle.
 * Controlling a vehicle means permission to start, stop or reverse it or to make it ignore signals.
 * @param v The vehicle which may or may not be controlled.
 * @param o The company which may or may not control this vehicle.
 * @return  True if the given company is allowed to control this vehicle.
 */
inline bool IsVehicleControlAllowed(const Vehicle *v, Owner o)
{
	return v->owner == o || (v->type == VehicleType::Train && IsTileOwner(v->tile, o) && !v->IsChainInDepot());
}

/**
 * Check whether _current_company can control this vehicle.
 * If this is not allowed, this function provides the appropriate error message.
 * @see IsVehicleControlAllowed
 * @param v The vehicle which may or may not be controlled.
 * @return  CommandCost indicating success or failure.
 */
inline CommandCost CheckVehicleControlAllowed(const Vehicle *v)
{
	if (v->type == VehicleType::Train && IsTileOwner(v->tile, _current_company) && !v->IsChainInDepot()) return CommandCost();
	return CheckOwnership(v->owner);
}

/**
 * Do signal states propagate from the tracks of one owner to the other?
 * @note This function should be consistent, so if it returns true for (a, b) and (b, c),
 * it should also return true for (a, c). Agreements between two companies are not, so signals go by the groups of
 * companies which agreements join.
 * @param o1 First track owner.
 * @param o2 Second track owner.
 * @return   True if tracks of the two owners are part of the same signal block.
 */
inline bool IsOneSignalBlock(Owner o1, Owner o2)
{
	if (o1 == o2 || IsInfrastructureSharingEnabled(VehicleType::Train)) return true;
	return o1.base() < MAX_COMPANIES && o2.base() < MAX_COMPANIES && _infra_signal_group[o1.base()] == _infra_signal_group[o2.base()];
}

#endif /* INFRASTRUCTURE_FUNC_H */
