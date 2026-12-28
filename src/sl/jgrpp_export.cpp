/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file jgrpp_export.cpp Writing savegames which unmodified JGRPP 0.74.0 can load. */

#include "../stdafx.h"
#include "jgrpp_export.h"
#include "extended_ver_sl.h"
#include "../base_station_base.h"
#include "../company_base.h"
#include "../company_colour.h"
#include "../company_func.h"
#include "../group.h"
#include "../industry.h"
#include "../newgrf_object.h"
#include "../object_base.h"
#include "../palette_func.h"
#include "../plans_base.h"
#include "../scope.h"
#include "../share_func.h"
#include "../signs_base.h"
#include "../tile_map.h"
#include "../town.h"
#include "../vehicle_base.h"

#include "../safeguards.h"

namespace {

/** Values which are exchanged with the live ones for the duration of the export. */
template <typename T>
struct SwapList {
	std::vector<std::pair<T *, T>> items;

	void Add(T &target, const T &value) { this->items.emplace_back(&target, value); }
	void Swap() { for (auto &[target, value] : this->items) std::swap(*target, value); }
};

/** Everything which differs from the live game in an exported savegame, except for the map. */
struct ExportState {
	SwapList<Owner> owners;
	SwapList<decltype(Company::share_owners)> share_owners;
	SwapList<Colours> colours;
	SwapList<decltype(Company::livery)> liveries;
	SwapList<Livery> group_liveries;
	SwapList<decltype(Object::recolour_offset)> object_colours;

	void Swap()
	{
		this->owners.Swap();
		this->share_owners.Swap();
		this->colours.Swap();
		this->liveries.Swap();
		this->group_liveries.Swap();
		this->object_colours.Swap();
	}
};

/** The export currently being written, if its values are swapped in. */
ExportState *_active_export = nullptr;

/** Owner as JGRPP 0.74.0 numbers it. Companies which no longer exist and do not fit become unowned. */
Owner ToExportOwner(Owner owner)
{
	if (owner >= LEGACY_MAX_COMPANIES && owner < OWNER_TOWN) return ToLegacyOwner(OWNER_NONE);
	return ToLegacyOwner(owner);
}

void CollectOwners(SwapList<Owner> &list)
{
	auto add = [&](Owner &owner) {
		const Owner exported = ToExportOwner(owner);
		if (exported != owner) list.Add(owner, exported);
	};
	for (BaseStation *st : BaseStation::Iterate()) add(st->owner);
	for (Vehicle *v : Vehicle::Iterate()) add(v->owner);
	for (Sign *si : Sign::Iterate()) add(si->owner);
	for (Plan *p : Plan::Iterate()) add(p->owner);
	for (Industry *ind : Industry::Iterate()) {
		add(ind->owner);
		add(ind->founder);
		add(ind->exclusive_supplier);
		add(ind->exclusive_consumer);
	}
	for (Town *town : Town::Iterate()) add(town->exclusivity);
	add(_local_company);
}

/** Put the assigned standard colours into the lists, and swap them in. */
void CollectColours(ExportState &state, std::span<const JgrppColourAssignment> assignments)
{
	for (Company *c : Company::Iterate()) {
		Colours company_colour = c->colour;
		auto liveries = c->livery;
		std::vector<std::pair<Group *, Livery>> groups;
		for (Group *g : Group::Iterate()) {
			if (g->owner == c->index) groups.emplace_back(g, g->livery);
		}

		bool changed = false;
		for (const JgrppColourAssignment &a : assignments) {
			if (a.company != c->index) continue;
			changed = true;
			const Colours old = a.primary ? c->livery[LiveryScheme::Default].colour1 : c->livery[LiveryScheme::Default].colour2;
			auto replace = [&](Livery &livery) {
				Colours &colour = a.primary ? livery.colour1 : livery.colour2;
				if (colour == old) colour = a.colour;
			};
			for (Livery &livery : liveries) replace(livery);
			for (auto &[group, livery] : groups) replace(livery);
			if (a.primary) company_colour = a.colour;
		}
		if (!changed) continue;

		state.colours.Add(c->colour, company_colour);
		state.liveries.Add(c->livery, liveries);
		for (auto &[group, livery] : groups) state.group_liveries.Add(group->livery, livery);
	}
	state.colours.Swap();
	state.liveries.Swap();
	state.group_liveries.Swap();

	/* Objects store their own copy of the company colour. */
	for (Object *obj : Object::Iterate()) {
		if (!IsTileType(obj->location.tile, TileType::Object)) continue;
		const Owner owner = GetTileOwner(obj->location.tile);
		if (std::ranges::none_of(assignments, [&](const JgrppColourAssignment &a) { return a.company == owner; })) continue;
		const ObjectSpec *spec = ObjectSpec::GetByTile(obj->location.tile);
		if (spec->callback_mask.Test(ObjectCallbackMask::Colour)) continue;
		state.object_colours.Add(obj->recolour_offset, Company::Get(owner)->GetCompanyRecolourOffset(LiveryScheme::Default, spec->flags.Test(ObjectFlag::Uses2CC)));
	}
	state.object_colours.Swap();
}

/** Squared distance between an RGB value and a standard company colour. */
uint32_t CompanyColourDistance(uint32_t rgb, Colours colour)
{
	const Colour pal = _cur_palette.palette[GetColourGradient(colour, Shade::Normal).p];
	const int r = static_cast<int>((rgb >> 16) & 255) - pal.r;
	const int g = static_cast<int>((rgb >> 8) & 255) - pal.g;
	const int b = static_cast<int>(rgb & 255) - pal.b;
	return r * r + g * g + b * b;
}

} // namespace

/**
 * Choose standard colours for all companies using RGB colours, or sharing their colour with another company.
 * Primary colours are kept different between companies, as JGRPP 0.74.0 expects.
 * @return The colours to save instead of the current ones.
 */
std::vector<JgrppColourAssignment> AssignJgrppCompanyColours()
{
	std::array<bool, to_underlying(Colours::End)> used{};
	std::vector<const Company *> duplicates;
	for (const Company *c : Company::Iterate()) {
		if (c->colour_rgb != COMPANY_RGB_DEFAULT) continue;
		if (used[to_underlying(c->colour)]) duplicates.push_back(c);
		used[to_underlying(c->colour)] = true;
	}

	std::vector<JgrppColourAssignment> result;
	auto assign = [&](CompanyID company, bool primary, uint32_t target, uint32_t reported) {
		Colours best = Colours::Begin;
		uint32_t best_distance = UINT32_MAX;
		for (uint i = 0; i < to_underlying(Colours::End); ++i) {
			if (primary && used[i]) continue;
			const uint32_t distance = CompanyColourDistance(target, static_cast<Colours>(i));
			if (distance < best_distance) {
				best = static_cast<Colours>(i);
				best_distance = distance;
			}
		}
		if (primary) used[to_underlying(best)] = true;
		result.push_back({company, primary, reported, best});
	};

	for (const Company *c : Company::Iterate()) {
		if (c->colour_rgb != COMPANY_RGB_DEFAULT) assign(c->index, true, c->colour_rgb, c->colour_rgb);
		if (c->colour2_rgb != COMPANY_RGB_DEFAULT) assign(c->index, false, c->colour2_rgb, c->colour2_rgb);
	}
	for (const Company *c : duplicates) {
		const Colour pal = _cur_palette.palette[GetColourGradient(c->colour, Shade::Normal).p];
		assign(c->index, true, (pal.r << 16) | (pal.g << 8) | pal.b, COMPANY_RGB_DEFAULT);
	}
	return result;
}

/**
 * Save the game in a form which unmodified JGRPP 0.74.0 can load.
 * The running game is left unchanged.
 * @param filename Name of the file in the save directory.
 * @param assignments Standard colours to save instead of the current company colours.
 * @pre No company has an ID of LEGACY_MAX_COMPANIES or higher.
 * @return The result of saving.
 */
SaveLoadResult SaveJgrppCompatible(const std::string &filename, std::span<const JgrppColourAssignment> assignments)
{
	for (const Company *c : Company::Iterate()) {
		if (c->index >= LEGACY_MAX_COMPANIES) return SaveLoadResult::Error;
	}

	WaitTillSaved();

	ExportState state;
	auto restore = scope_guard([&]() {
		_active_export = nullptr;
		state.Swap();
		_sl_export_jgrpp = false;
		SlXvSetCurrentState();
	});
	CollectColours(state, assignments);
	CollectOwners(state.owners);
	state.owners.Swap();
	/* Holdings are rounded down to the 25% steps of JGRPP 0.74.0. */
	for (Company *c : Company::Iterate()) state.share_owners.Add(c->share_owners, GetLegacyShareOwners(c));
	state.share_owners.Swap();
	_active_export = &state;
	_sl_export_jgrpp = true;

	return SaveOrLoad(filename, SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::Save, false);
}

JgrppExportSuspendScope::JgrppExportSuspendScope() : suspended(_active_export != nullptr)
{
	if (this->suspended) _active_export->Swap();
}

JgrppExportSuspendScope::~JgrppExportSuspendScope()
{
	if (this->suspended) _active_export->Swap();
}
