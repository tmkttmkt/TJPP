/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file randomizer_sl.cpp Code handling saving and loading of script randomizers. */

#include "../stdafx.h"
#include "../script/api/script_object.hpp"
#include "saveload.h"
#include "../sl/extended_ver_sl.h"

#include "../safeguards.h"

namespace upstream_sl {

static const SaveLoad _randomizer_desc[] = {
	SLE_VAR(Randomizer, state[0], VarTypes::U32),
	SLE_VAR(Randomizer, state[1], VarTypes::U32),
};

struct SRNDChunkHandler : ChunkHandler {
	SRNDChunkHandler() : ChunkHandler("SRND", ChunkType::Table)
	{}

	void Save() const override
	{
		SlTableHeader(_randomizer_desc);

		for (Owner owner = OWNER_BEGIN; owner < OWNER_END; ++owner) {
			if (_sl_export_jgrpp && owner >= LEGACY_MAX_COMPANIES && owner < OWNER_TOWN) continue;
			SlSetArrayIndex(_sl_export_jgrpp ? ToLegacyOwner(owner) : owner);
			SlObject(&ScriptObject::GetRandomizer(owner), _randomizer_desc);
		}
	}

	void Load() const override
	{
		SlTableHeader(_randomizer_desc);

		int array_index;
		while ((array_index = SlIterateArray()) != -1) {
			if (array_index >= OWNER_END.base()) SlErrorCorrupt("Invalid script randomizer owner");
			Owner index(static_cast<uint8_t>(array_index));
			/* Older savegames number the town, none, water and deity owners from 15 upwards. */
			if (SlXvIsFeatureMissing(XSLFI_COMPANIES_240)) index = ConvertLegacyOwner(index);
			SlObject(&ScriptObject::GetRandomizer(index), _randomizer_desc);
		}
	}
};

static const SRNDChunkHandler SRND;
static const ChunkHandlerRef randomizer_chunk_handlers[] = {
	SRND,
};

extern const ChunkHandlerTable _randomizer_chunk_handlers(randomizer_chunk_handlers);

};
