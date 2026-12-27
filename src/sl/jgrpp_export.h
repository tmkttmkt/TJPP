/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file jgrpp_export.h Writing savegames which unmodified JGRPP 0.74.0 can load. */

#ifndef SL_JGRPP_EXPORT_H
#define SL_JGRPP_EXPORT_H

#include "saveload_func.h"
#include "../company_type.h"
#include "../gfx_type.h"
#include <span>
#include <string>
#include <vector>

/** Replacement of a company colour by one of the standard colours. */
struct JgrppColourAssignment {
	CompanyID company; ///< Company whose colour is replaced.
	bool primary;      ///< Whether this is the primary or the secondary colour.
	uint32_t rgb;      ///< RGB colour being replaced, or COMPANY_RGB_DEFAULT for a colour shared with another company.
	Colours colour;    ///< Standard colour to save instead.
};

std::vector<JgrppColourAssignment> AssignJgrppCompanyColours();
SaveLoadResult SaveJgrppCompatible(const std::string &filename, std::span<const JgrppColourAssignment> assignments);

/**
 * While a JGRPP export is running, show the unconverted game state for the lifetime of this object.
 * Scripts must not see the owners and colours which are only meant for the savegame.
 */
class JgrppExportSuspendScope {
	bool suspended;

public:
	JgrppExportSuspendScope();
	~JgrppExportSuspendScope();
};

#endif /* SL_JGRPP_EXPORT_H */
