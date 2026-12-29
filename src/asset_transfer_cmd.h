/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file asset_transfer_cmd.h Commands which move property between companies. */

#ifndef ASSET_TRANSFER_CMD_H
#define ASSET_TRANSFER_CMD_H

#include "asset_transfer_type.h"
#include "command_type.h"
#include "share_cmd.h"

DEF_CMD_TUPLE_NT (Commands::AssetSpinoff,      CmdAssetSpinoff,      {}, CommandType::MoneyManagement, CmdDataT<Money, Money, AssetSelection>)
DEF_CMD_TUPLE_NT (Commands::AssetTransfer,     CmdAssetTransfer,     {}, CommandType::MoneyManagement, CmdDataT<CompanyID, Money, Money, AssetSelection>)
DEF_CMD_TUPLE_NT (Commands::AssetOfferRespond, CmdAssetOfferRespond, {}, CommandType::MoneyManagement, CmdDataT<ShareOfferID, ShareOfferAction, Money>)

#endif /* ASSET_TRANSFER_CMD_H */
