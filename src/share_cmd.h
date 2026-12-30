/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file share_cmd.h Commands related to company shares. */

#ifndef SHARE_CMD_H
#define SHARE_CMD_H

#include "command_type.h"
#include "share_type.h"

/** What to do with an open share offer. */
enum class ShareOfferAction : uint8_t {
	Accept,  ///< The buyer takes the offer.
	Reject,  ///< The buyer or the issuing company refuses the offer.
	Cancel,  ///< The seller withdraws the offer.
	Approve, ///< The issuing company agrees to the transfer.
	End,     ///< End marker.
};

/** What to do with an open tender offer. */
enum class ShareTenderAction : uint8_t {
	Accept,   ///< A holder sells shares to the offering company.
	Withdraw, ///< The offering company ends the offer.
	End,      ///< End marker.
};

DEF_CMD_TUPLE_NT (Commands::ShareOfferCreate,  CmdShareOfferCreate,  {}, CommandType::MoneyManagement, CmdDataT<CompanyID, CompanyID, uint32_t, Money>)
DEF_CMD_TUPLE_NT (Commands::ShareOfferRespond, CmdShareOfferRespond, {}, CommandType::MoneyManagement, CmdDataT<ShareOfferID, ShareOfferAction, Money>)
DEF_CMD_TUPLE_NT (Commands::SharePublish,       CmdSharePublish,       {}, CommandType::MoneyManagement, CmdDataT<uint32_t, Money>)
DEF_CMD_TUPLE_NT (Commands::ShareMarketTrade,   CmdShareMarketTrade,   {}, CommandType::MoneyManagement, CmdDataT<CompanyID, bool, uint32_t, Money>)
DEF_CMD_TUPLE_NT (Commands::ShareTenderCreate,  CmdShareTenderCreate,  {}, CommandType::MoneyManagement, CmdDataT<CompanyID, Money, bool>)
DEF_CMD_TUPLE_NT (Commands::ShareTenderRespond, CmdShareTenderRespond, {}, CommandType::MoneyManagement, CmdDataT<ShareOfferID, ShareTenderAction, uint32_t>)
DEF_CMD_TUPLE_NT (Commands::ShareSetDividend,   CmdShareSetDividend,   {}, CommandType::CompanySetting,  CmdDataT<uint8_t>)
DEF_CMD_TUPLE_NT (Commands::ShareFoundSubsidiary, CmdShareFoundSubsidiary, {}, CommandType::MoneyManagement, CmdDataT<Money>)
DEF_CMD_TUPLE_NT (Commands::ShareEvict,           CmdShareEvict,           {}, CommandType::CompanySetting,  CmdDataT<CompanyID>)
DEF_CMD_TUPLE_NT (Commands::ShareIssue,           CmdShareIssue,           {}, CommandType::MoneyManagement, CmdDataT<uint32_t, Money>)
DEF_CMD_TUPLE_NT (Commands::ShareAllot,           CmdShareAllot,           {}, CommandType::MoneyManagement, CmdDataT<CompanyID, uint32_t, Money>)
DEF_CMD_TUPLE_NT (Commands::ShareIssueApprove,    CmdShareIssueApprove,    {}, CommandType::CompanySetting,  CmdDataT<CompanyID, uint32_t>)
DEF_CMD_TUPLE_NT (Commands::ShareMoneyRequest,         CmdShareMoneyRequest,         {}, CommandType::MoneyManagement, CmdDataT<CompanyID, Money>)
DEF_CMD_TUPLE_NT (Commands::ShareMoneyRequestAsParent, CmdShareMoneyRequestAsParent, {}, CommandType::MoneyManagement, CmdDataT<CompanyID, Money>)
DEF_CMD_TUPLE_NT (Commands::ShareMoneyApprove,         CmdShareMoneyApprove,         {}, CommandType::MoneyManagement, CmdDataT<ShareOfferID>)

#endif /* SHARE_CMD_H */
