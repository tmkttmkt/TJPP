/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file asset_transfer_gui.cpp Group management, subsidiaries and asset transfers. */

#include "stdafx.h"
#include "asset_transfer.h"
#include "asset_transfer_cmd.h"
#include "asset_transfer_gui.h"
#include "command_func.h"
#include "company_base.h"
#include "company_func.h"
#include "company_gui.h"
#include "core/string_consumer.hpp"
#include "currency_func.h"
#include "dropdown_func.h"
#include "dropdown_type.h"
#include "error.h"
#include "gfx_func.h"
#include "group.h"
#include "news_func.h"
#include "querystring_gui.h"
#include "share_base.h"
#include "share_cmd.h"
#include "share_func.h"
#include "share_gui.h"
#include "station_base.h"
#include "station_map.h"
#include "strings_func.h"
#include "textbuf_gui.h"
#include "tilehighlight_func.h"
#include "viewport_func.h"
#include "window_func.h"
#include "window_gui.h"
#include "zoom_func.h"

#include "widgets/asset_transfer_widget.h"

#include "table/sprites.h"
#include "table/strings.h"

#include <chrono>
#include <map>

#include "safeguards.h"

/** Tiles marked on the map by the open window. */
static std::map<TileIndex, AssetHighlight> _asset_highlight;

AssetHighlight GetAssetTransferHighlight(TileIndex tile)
{
	if (_asset_highlight.empty()) return AssetHighlight::None;
	auto it = _asset_highlight.find(tile);
	return it == _asset_highlight.end() ? AssetHighlight::None : it->second;
}

static constexpr StringID ASSET_DEPARTMENT_NAMES[ASSET_LAND_DEPARTMENTS] = {
	STR_ASSET_DEPT_RAIL, STR_ASSET_DEPT_TRAM, STR_ASSET_DEPT_ROAD, STR_ASSET_DEPT_WATER, STR_ASSET_DEPT_AIR, STR_ASSET_DEPT_OTHER, STR_ASSET_DEPT_STOPS,
};

/** Names of the vehicle types of an agreement. */
static std::string GetAgreementTypeNames(uint8_t types)
{
	static constexpr std::pair<VehicleType, StringID> NAMES[] = {
		{VehicleType::Train, STR_ASSET_TYPE_RAIL}, {VehicleType::Road, STR_ASSET_TYPE_ROAD},
		{VehicleType::Ship, STR_ASSET_TYPE_WATER}, {VehicleType::Aircraft, STR_ASSET_TYPE_AIR},
	};
	std::string result;
	for (const auto &[type, name] : NAMES) {
		if (!HasBit(types, to_underlying(type))) continue;
		if (!result.empty()) result += ", ";
		result += GetString(name);
	}
	return result;
}

/** A line of the list of offers and agreements. */
struct AssetListRow {
	ShareOfferID offer = 0; ///< The offer, 0 for an agreement.
	InfraAgreement agreement{};
};

struct AssetTransferWindow : Window {
	ButtonReasons reasons; ///< Why buttons are disabled.
	WidgetID tab = WID_AT_TAB_FOUND;
	std::vector<CompanyID> subsidiaries;
	Scrollbar *child_scroll = nullptr;
	AssetSelection selection{};
	CompanyID dest = CompanyID::Invalid(); ///< Existing company, never the spin-off sentinel.
	Money capital = 100000;
	Money price = 100000;
	Money debt = 0;             ///< Loan which goes along.
	WidgetID query_widget = INVALID_WIDGET;

	AssetDepartment picking{};  ///< Department an area is being dragged for.
	bool subtracting = false;   ///< Whether the dragged area is taken out.
	int dragging_widget = -1;   ///< Button of the drag tool, -1 when not dragging.

	AssetTransferPlan plan{};
	CommandCost result{};
	ShareOfferID offer = 0;     ///< Selected offer, 0 if none.
	Money confirmed_payment = 0; ///< Limit shown when opening the acceptance dialog.
	std::vector<AssetListRow> rows;
	std::vector<GroupID> dropdown_groups;
	std::vector<AssetTrackSection> sections; ///< Sections listed by the last check.
	bool sections_only = false;              ///< Whether nothing but sections is selected.
	std::optional<Money> price_before;       ///< Price which was set before that.
	std::chrono::steady_clock::time_point planned{}; ///< When the transfer was last worked out.
	Scrollbar *vscroll = nullptr;

	static constexpr size_t MAX_LISTED_SECTIONS = 200;
	static constexpr uint SUMMARY_LINES = 14;

	AssetTransferWindow(WindowDesc &desc, WindowNumber window_number) : Window(desc)
	{
		this->CreateNestedTree();
		this->vscroll = this->GetScrollbar(WID_AT_SCROLLBAR);
		this->child_scroll = this->GetScrollbar(WID_AT_CHILD_SCROLLBAR);
		this->GetWidget<NWidgetStacked>(WID_AT_BODY)->independent_planes = true;
		this->GetWidget<NWidgetStacked>(WID_AT_INPUT)->independent_planes = true;
		this->FinishInitNested(window_number);
		this->owner = this->GetCompany();
		this->Recalculate();
	}

	void Close(int data = 0) override
	{
		this->StopDragging();
		_asset_highlight.clear();
		MarkWholeScreenDirty();
		this->Window::Close(data);
	}

	CompanyID GetCompany() const { return static_cast<CompanyID>(this->window_number); }

	bool IsCurrent() const
	{
		return _settings_game.economy.allow_shares && Company::IsValidID(_local_company) && _local_company == this->GetCompany();
	}

	void SwitchTab(WidgetID widget)
	{
		if (this->tab == widget) return;
		this->StopDragging();
		this->CloseChildWindows(WindowClass::QueryString);
		this->CloseChildWindows(WindowClass::ConfirmPopupQuery);
		this->tab = widget;
		this->offer = 0;
		this->GetWidget<NWidgetStacked>(WID_AT_BODY)->SetDisplayedPlane(widget == WID_AT_TAB_FOUND ? 0 : 1);
		this->GetWidget<NWidgetStacked>(WID_AT_INPUT)->SetDisplayedPlane(widget == WID_AT_TAB_OFFERS ? 1 : 0);
		this->GetWidget<NWidgetStacked>(WID_AT_ACTIONS)->SetDisplayedPlane(widget == WID_AT_TAB_OFFERS ? 1 : 0);
		this->Recalculate();
		this->ReInit();
	}

	/** The same player, company slot and funds checks as for founding from the company window. */
	StringID FoundRefusal() const
	{
		const StringID refusal = GetShareCommandRefusal(Commands::ShareFoundSubsidiary);
		if (refusal != STR_NULL) return refusal;
		if (!Company::CanAllocateItem()) return STR_ERROR_SHARES_TOO_MANY_COMPANIES;
		return GetShareFunds(this->GetCompany()) <= 0 ? STR_ASSET_NO_FUNDS : STR_NULL;
	}

	void RefreshOffers()
	{
		this->rows.clear();
		const AssetOffer *selected = nullptr;
		for (const AssetOffer &o : _share_state.asset_offers) {
			if (o.seller != this->GetCompany() && o.buyer != this->GetCompany()) continue;
			this->rows.push_back({o.id, {}});
			if (o.id == this->offer) selected = &o;
		}
		for (const InfraAgreement &a : _share_state.agreements) this->rows.push_back({0, a});
		this->vscroll->SetCount(this->rows.size());
		if (selected == nullptr) {
			this->offer = 0;
			return;
		}

		const AssetOffer &o = *selected;
		AssetSelection offered;
		DeserialisationBuffer buffer(o.selection.data(), o.selection.size());
		if (!offered.Deserialise(buffer, {}) || buffer.error) {
			this->result = CommandCost(STR_ERROR_ASSET_CHANGED);
			return;
		}
		this->result = PlanAssetTransfer(this->plan, o.seller, o.buyer, o.price, offered, o.debt);
		if (this->result.Succeeded() && (this->plan.signature != o.signature || this->plan.giver_payment > o.max_payment)) {
			this->result = CommandCost(STR_ERROR_ASSET_CHANGED);
		}
	}

	/** Work out again what the selection, or the selected offer, would do. */
	void Recalculate()
	{
		/* Sections which moved away are forgotten. */
		std::erase_if(this->selection.sections, [&](const AssetSection &s) { return !HasAssetSectionTrack(s, this->GetCompany()); });
		this->UpdateSectionPrice();
		this->planned = std::chrono::steady_clock::now();
		this->plan = {};
		this->result = CommandCost();
		switch (this->tab) {
			case WID_AT_TAB_FOUND:
				this->subsidiaries.clear();
				for (const Company *c : Company::Iterate()) {
					if (c->index != this->GetCompany() && IsInShareGroup(this->GetCompany(), c->index)) this->subsidiaries.push_back(c->index);
				}
				this->child_scroll->SetCount(this->subsidiaries.size());
				break;

			case WID_AT_TAB_OFFERS:
				this->RefreshOffers();
				break;

			case WID_AT_TAB_SPINOFF:
				this->result = PlanAssetTransfer(this->plan, this->GetCompany(), ASSET_NEW_COMPANY, this->capital, this->GetSelection(), this->debt);
				break;

			case WID_AT_TAB_TRANSFER:
				if (!Company::IsValidID(this->dest)) {
					this->dest = CompanyID::Invalid();
					this->result = CommandCost(Company::GetNumItems() > 1 ? STR_ASSET_SELECT_DEST : STR_ASSET_NO_DEST);
					break;
				}
				this->result = PlanAssetTransfer(this->plan, this->GetCompany(), this->dest, this->price, this->selection, this->debt);
				if (this->result.Succeeded() && !HasFullShareControl(this->GetCompany(), this->dest) &&
						std::ranges::count(_share_state.asset_offers, this->GetCompany(), &AssetOffer::seller) >= MAX_SHARE_OFFERS_PER_COMPANY) {
					this->result = CommandCost(STR_ERROR_SHARES_TOO_MANY_OFFERS);
				}
				break;
		}
		this->UpdateHighlight();
		this->SetDirty();
	}

	void UpdateHighlight()
	{
		if (this->plan.tiles.empty() && this->plan.stations.empty() && _asset_highlight.empty()) return;
		_asset_highlight.clear();
		for (const auto &[tile, parts] : this->plan.tiles) _asset_highlight[tile] = AssetHighlight::Moves;
		this->MarkStations();
		for (TileIndex tile : this->plan.filled) _asset_highlight[tile] = AssetHighlight::Filled;
		for (TileIndex tile : this->plan.left_over) _asset_highlight.try_emplace(tile, AssetHighlight::Stays);
		MarkWholeScreenDirty();
	}

	/** Mark every tile of the stations of the plan, going over the map once. */
	void MarkStations()
	{
		if (this->plan.stations.empty()) return;
		std::map<StationID, const AssetStation *> stations;
		for (const AssetStation &st : this->plan.stations) stations[st.station] = &st;

		std::vector<std::vector<std::pair<TileIndex, const AssetStation *>>> found(ASSET_MAP_PARTS);
		ForEachAssetMapPart([&](uint part, TileIndex begin, TileIndex end) {
			for (TileIndex tile = begin; tile < end; ++tile) {
				if (!IsTileType(tile, TileType::Station)) continue;
				auto it = stations.find(GetStationIndex(tile));
				if (it != stations.end()) found[part].emplace_back(tile, it->second);
			}
		});

		for (const auto &part : found) {
			for (const auto &[tile, st] : part) {
				if (!st->moves) {
					/* The road may move even when the station stays. */
					_asset_highlight.try_emplace(tile, AssetHighlight::Stays);
					continue;
				}
				/* A part which does not belong to the deciding department goes along. */
				const bool deciding_part = HasBit(GetAssetStationTileDepartments(tile), to_underlying(st->decides));
				_asset_highlight[tile] = deciding_part ? AssetHighlight::Moves : AssetHighlight::Along;
			}
		}
	}

	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		if (!gui_scope) return;
		if (!this->IsCurrent()) {
			this->Close();
			return;
		}
		this->Recalculate();
	}

	/**
	 * Vehicles and the map change without the share data changing. Working out a transfer goes through the whole map,
	 * which takes long, so it is not done every time.
	 */
	void OnHundredthTick() override
	{
		if (this->IsCurrent() && this->tab != WID_AT_TAB_FOUND && std::chrono::steady_clock::now() - this->planned < std::chrono::seconds(10)) {
			this->SetDirty();
			return;
		}
		this->OnInvalidateData();
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		if (widget >= WID_AT_LABEL && widget < WID_AT_LAND) return GetString(STR_ASSET_DEPT_LABEL, ASSET_DEPARTMENT_NAMES[widget - WID_AT_LABEL]);
		if (widget >= WID_AT_LAND && widget < WID_AT_ADD) {
			static constexpr StringID MODES[] = {STR_ASSET_LAND_NONE, STR_ASSET_LAND_SOME, STR_ASSET_LAND_ALL};
			return GetString(MODES[to_underlying(this->selection.land[widget - WID_AT_LAND].mode)]);
		}
		if (widget >= WID_AT_VEHICLES && widget < WID_AT_VEHICLES + static_cast<int>(ASSET_VEHICLE_DEPARTMENTS)) {
			static constexpr StringID MODES[] = {STR_ASSET_VEHICLES_NONE, STR_ASSET_VEHICLES_SOME, STR_ASSET_VEHICLES_ALL};
			return GetString(MODES[to_underlying(this->selection.vehicles[widget - WID_AT_VEHICLES].mode)]);
		}
		switch (widget) {
			case WID_AT_CAPTION: return GetString(STR_ASSET_CAPTION, this->GetCompany());
			case WID_AT_FUNDS: return GetString(STR_ASSET_FUNDS, GetShareFunds(this->GetCompany()));
			case WID_AT_FILL_GAPS: return GetString(this->selection.fill_gaps ? STR_ASSET_FILL_ON : STR_ASSET_FILL_OFF);
			case WID_AT_DEST:
				if (this->tab == WID_AT_TAB_SPINOFF) return GetString(STR_ASSET_DEST_NEW);
				return Company::IsValidID(this->dest) ? GetString(STR_ASSET_DEST_COMPANY, this->dest) : GetString(STR_ASSET_SELECT_DEST);
			case WID_AT_AMOUNT:
				return this->tab == WID_AT_TAB_SPINOFF ? GetString(STR_ASSET_AMOUNT_CAPITAL, this->capital) : GetString(STR_ASSET_AMOUNT_PRICE, this->price);
			case WID_AT_DEBT:
				return GetString(STR_ASSET_AMOUNT_DEBT, this->debt);
			case WID_AT_EXECUTE:
				if (this->tab == WID_AT_TAB_SPINOFF) return GetString(STR_ASSET_DO_SPINOFF);
				return GetString(Company::IsValidID(this->dest) && HasFullShareControl(this->GetCompany(), this->dest) ? STR_ASSET_DO_TRANSFER : STR_ASSET_DO_OFFER);
			default: return this->Window::GetWidgetString(widget, stringid);
		}
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		if (widget == WID_AT_SUMMARY) {
			size.width = std::max<uint>(size.width, ScaleGUITrad(480));
			size.height = SUMMARY_LINES * GetCharacterHeight(FontSize::Normal) + padding.height;
		} else if (widget == WID_AT_LIST || widget == WID_AT_CHILDREN) {
			size.width = std::max<uint>(size.width, ScaleGUITrad(480));
			resize.height = GetCharacterHeight(FontSize::Normal);
			size.height = (widget == WID_AT_CHILDREN ? 9 : 6) * resize.height + padding.height;
		} else if (widget >= WID_AT_LABEL && widget < WID_AT_LAND) {
			/* The rows only line up when each column is equally wide in all of them. */
			for (StringID name : ASSET_DEPARTMENT_NAMES) {
				size.width = std::max<uint>(size.width, GetStringBoundingBox(GetString(STR_ASSET_DEPT_LABEL, name)).width);
			}
		} else if ((widget >= WID_AT_LAND && widget < WID_AT_DEST) || (widget >= WID_AT_FILL && widget <= WID_AT_FILL_END)) {
			/* The text of the mode buttons changes, so make room for the longest one. */
			size.width = std::max<uint>(size.width, ScaleGUITrad(90));
			for (StringID text : {STR_ASSET_LAND_NONE, STR_ASSET_LAND_SOME, STR_ASSET_LAND_ALL, STR_ASSET_ADD, STR_ASSET_SUBTRACT,
					STR_ASSET_VEHICLES_NONE, STR_ASSET_VEHICLES_SOME, STR_ASSET_VEHICLES_ALL, STR_ASSET_GROUPS}) {
				size.width = std::max<uint>(size.width, GetStringBoundingBox(text).width + padding.width);
			}
		}
	}

	/** Player restrictions are separate from the asset plan, which can still be inspected. */
	StringID PlanRefusal() const
	{
		const Commands command = this->tab == WID_AT_TAB_OFFERS ? Commands::AssetOfferRespond :
				this->tab == WID_AT_TAB_SPINOFF ? Commands::AssetSpinoff : Commands::AssetTransfer;
		const StringID refusal = GetShareCommandRefusal(command);
		if (refusal != STR_NULL) return refusal;
		if (this->tab == WID_AT_TAB_OFFERS && this->offer == 0) return STR_ASSET_SELECT_OFFER;
		if (this->tab == WID_AT_TAB_SPINOFF && !Company::CanAllocateItem()) return STR_ERROR_SHARES_TOO_MANY_COMPANIES;
		if (this->tab != WID_AT_TAB_OFFERS && !CanPayOutShareFunds(this->GetCompany())) return STR_ERROR_ASSET_OTHER_SHAREHOLDERS;
		if (this->result.Succeeded()) return STR_NULL;
		const StringID message = this->result.GetErrorMessage();
		if (message == STR_ERROR_SHARES_NO_DIRECT_TRADE) return STR_ASSET_NO_TRADE;
		if (message == STR_ERROR_SHARES_OWN_FUNDS) return STR_ASSET_NO_FUNDS;
		return message == INVALID_STRING_ID || message == STR_NULL ? STR_ERROR_CAN_T_TRANSFER_ASSETS : message;
	}

	std::vector<std::string> GetSummary() const
	{
		std::vector<std::string> lines;
		uint moving_stations = 0;
		for (const AssetStation &st : this->plan.stations) {
			if (st.moves) moving_stations++;
		}
		const StringID message = this->PlanRefusal();
		if (message != STR_NULL) lines.push_back(GetString(STR_ASSET_SUMMARY_REFUSED, message));
		if ((this->tab == WID_AT_TAB_OFFERS && this->offer == 0) ||
				(this->tab == WID_AT_TAB_TRANSFER && !Company::IsValidID(this->dest))) return lines;
		lines.push_back(GetString(STR_ASSET_SUMMARY_COUNTS, this->plan.tiles.size(), moving_stations, this->plan.vehicles.size()));
		lines.push_back(GetString(STR_ASSET_SUMMARY_VALUE, this->plan.value, this->plan.giver_payment, this->plan.receiver_payment));
		if (this->plan.debt != 0) lines.push_back(GetString(STR_ASSET_SUMMARY_DEBT, this->plan.debt));
		for (const AssetAgreement &a : this->plan.agreements) {
			const std::string types = GetAgreementTypeNames(a.types);
			if (a.first == ASSET_NEW_COMPANY || a.second == ASSET_NEW_COMPANY) {
				lines.push_back(GetString(STR_ASSET_SUMMARY_AGREEMENT_NEW, a.first == ASSET_NEW_COMPANY ? a.second : a.first, types));
			} else {
				lines.push_back(GetString(STR_ASSET_SUMMARY_AGREEMENT, a.first, a.second, types));
			}
		}

		/* Track: what is added, what stays cut off and what arrives without anything to serve. */
		if (!this->plan.filled.empty()) lines.push_back(GetString(STR_ASSET_SUMMARY_FILLED, this->plan.filled.size()));
		std::string left;
		for (const auto &[count, name] : std::initializer_list<std::pair<uint, StringID>>{
				{this->plan.open_gaps, STR_ASSET_LEFT_GAPS}, {this->plan.dead_ends, STR_ASSET_LEFT_DEAD_ENDS},
				{this->plan.shared_sections, STR_ASSET_LEFT_SHARED}, {this->plan.station_sections, STR_ASSET_LEFT_STATIONS},
				{this->plan.kept_out_sections, STR_ASSET_LEFT_KEPT_OUT}, {this->plan.blocked_sections, STR_ASSET_LEFT_BLOCKED}}) {
			if (count == 0) continue;
			if (!left.empty()) left += ", ";
			left += GetString(name, count);
		}
		if (!left.empty()) lines.push_back(GetString(STR_ASSET_SUMMARY_LEFT_OVER, std::move(left)));
		if (this->plan.stray_sections != 0) lines.push_back(GetString(STR_ASSET_SUMMARY_STRAY, this->plan.stray_sections));

		/* Stations with more than one kind of part, and stations which stay although they are selected. */
		std::vector<std::string> stations;
		for (const AssetStation &st : this->plan.stations) {
			const BaseStation *bst = BaseStation::GetIfValid(st.station);
			if (bst == nullptr) continue;
			const bool mixed = CountBits(st.departments) > 1;
			if (st.moves && !mixed) continue;
			const StringID outcome = !st.moves ? STR_ASSET_STATION_STAYS : STR_ASSET_STATION_MOVES_ALL;
			stations.push_back(GetString(Station::IsExpected(bst) ? STR_ASSET_SUMMARY_STATION : STR_ASSET_SUMMARY_WAYPOINT,
					st.station, ASSET_DEPARTMENT_NAMES[to_underlying(st.decides)], outcome));
		}
		for (size_t i = 0; i < stations.size(); i++) {
			if (lines.size() + 1 >= SUMMARY_LINES && i + 1 < stations.size()) {
				lines.push_back(GetString(STR_ASSET_SUMMARY_MORE, stations.size() - i));
				break;
			}
			lines.push_back(stations[i]);
		}
		return lines;
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		if (widget == WID_AT_SUMMARY) {
			const Rect ir = r.Shrink(WidgetDimensions::scaled.framerect);
			int y = ir.top;
			for (const std::string &line : this->GetSummary()) {
				if (y + GetCharacterHeight(FontSize::Normal) > ir.bottom + 1) break;
				DrawString(ir.left, ir.right, y, line);
				y += GetCharacterHeight(FontSize::Normal);
			}
			return;
		}
		if (widget == WID_AT_CHILDREN) {
			const Rect ir = r.Shrink(WidgetDimensions::scaled.framerect);
			if (this->subsidiaries.empty()) {
				DrawString(ir.left, ir.right, ir.top, STR_ASSET_NO_CHILDREN);
				return;
			}
			int y = ir.top;
			auto [first, last] = this->child_scroll->GetVisibleRangeIterators(this->subsidiaries);
			for (auto it = first; it != last; ++it, y += GetCharacterHeight(FontSize::Normal)) {
				if (!Company::IsValidID(*it)) continue;
				const CompanyID parent = GetParentCompany(*it);
				if (Company::IsValidID(parent)) DrawString(ir.left, ir.right, y, GetString(STR_ASSET_CHILD, *it, *it, parent));
			}
			return;
		}
		if (widget != WID_AT_LIST) return;

		const Rect ir = r.Shrink(WidgetDimensions::scaled.framerect);
		int y = ir.top;
		if (this->rows.empty()) {
			DrawString(ir.left, ir.right, y, STR_ASSET_LIST_EMPTY);
			return;
		}
		auto [first, last] = this->vscroll->GetVisibleRangeIterators(this->rows);
		for (auto it = first; it != last; ++it, y += GetCharacterHeight(FontSize::Normal)) {
			if (it->offer != 0) {
				if (it->offer == this->offer) {
					GfxFillRect(r.left + 1, y, r.right - 1, y + GetCharacterHeight(FontSize::Normal) - 1, PC_DARK_BLUE);
				}
				auto o = std::ranges::find(_share_state.asset_offers, it->offer, &AssetOffer::id);
				if (o == _share_state.asset_offers.end()) continue;
				DrawString(ir.left, ir.right, y, GetString(STR_ASSET_LIST_OFFER, o->id, o->seller, o->buyer, o->price, o->debt));
			} else {
				DrawString(ir.left, ir.right, y, GetString(STR_ASSET_LIST_AGREEMENT, it->agreement.first, it->agreement.second, GetAgreementTypeNames(it->agreement.types)));
			}
		}
	}

	void SetAction(WidgetID widget, StringID refusal, StringID tip)
	{
		this->reasons.Set(this, widget, tip, refusal);
	}

	bool OnTooltip([[maybe_unused]] Point pt, WidgetID widget, TooltipCloseCondition close_cond) override
	{
		return this->reasons.ShowTooltip(this, widget, close_cond);
	}

	void OnPaint() override
	{
		if (!this->IsCurrent()) return;
		for (WidgetID id = WID_AT_TAB_FOUND; id <= WID_AT_TAB_OFFERS; ++id) this->SetWidgetLoweredState(id, id == this->tab);

		if (this->tab == WID_AT_TAB_FOUND) {
			this->SetAction(WID_AT_FOUND, this->FoundRefusal(), STR_COMPANY_VIEW_FOUND_TOOLTIP);
		} else if (this->tab == WID_AT_TAB_OFFERS) {
			auto it = std::ranges::find(_share_state.asset_offers, this->offer, &AssetOffer::id);
			const bool found = this->offer != 0 && it != _share_state.asset_offers.end();
			const StringID refusal = GetShareCommandRefusal(Commands::AssetOfferRespond);
			const StringID incoming = found && it->buyer == this->GetCompany() ? refusal : STR_ASSET_INCOMING_TIP;
			this->SetAction(WID_AT_ACCEPT, incoming != STR_NULL ? incoming : this->PlanRefusal(), STR_ASSET_INCOMING_TIP);
			this->SetAction(WID_AT_REJECT, incoming, STR_ASSET_INCOMING_TIP);
			this->SetAction(WID_AT_CANCEL, found && it->seller == this->GetCompany() ? refusal : STR_ASSET_OUTGOING_TIP, STR_ASSET_OUTGOING_TIP);
		} else {
			for (WidgetID d = 0; d < ASSET_VEHICLE_DEPARTMENTS; d++) {
				this->SetAction(WID_AT_GROUPS + d, this->selection.vehicles[d].mode != AssetSelectMode::Some ? STR_ASSET_REASON_GROUPS_MODE : STR_NULL, STR_ASSET_GROUPS_TOOLTIP);
			}
			this->SetAction(WID_AT_DEST, this->tab == WID_AT_TAB_SPINOFF ? STR_ASSET_TAB_SPINOFF_TIP :
					Company::GetNumItems() <= 1 ? STR_ASSET_NO_DEST : STR_NULL, STR_ASSET_DEST_TOOLTIP);
			this->SetAction(WID_AT_SECTIONS, this->tab == WID_AT_TAB_SPINOFF ? STR_ASSET_SECTIONS_EXISTING : STR_NULL, STR_ASSET_SECTIONS_TOOLTIP);
			this->SetAction(WID_AT_DEBT, Company::Get(this->GetCompany())->current_loan == 0 && this->debt == 0 ? STR_ASSET_NO_LOAN : STR_NULL, STR_ASSET_DEBT_TOOLTIP);
			this->SetAction(WID_AT_EXECUTE, this->PlanRefusal(), STR_ASSET_DO_TOOLTIP);
		}
		this->DrawWidgets();
	}

	void StopDragging()
	{
		if (this->dragging_widget != -1) ResetObjectToPlace();
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		if (!this->IsCurrent()) return;
		if (widget >= WID_AT_TAB_FOUND && widget <= WID_AT_TAB_OFFERS) {
			this->SwitchTab(widget);
			return;
		}
		if (widget >= WID_AT_LAND && widget < WID_AT_ADD) {
			AssetLandSelection &land = this->selection.land[widget - WID_AT_LAND];
			land.mode = static_cast<AssetSelectMode>((to_underlying(land.mode) + 1) % to_underlying(AssetSelectMode::End));
			this->Recalculate();
			return;
		}
		if (widget >= WID_AT_ADD && widget < WID_AT_VEHICLES) {
			const bool was = this->dragging_widget == widget;
			this->StopDragging();
			if (was) return;
			this->subtracting = widget >= WID_AT_SUBTRACT;
			this->picking = static_cast<AssetDepartment>(widget - (this->subtracting ? WID_AT_SUBTRACT : WID_AT_ADD));
			SetObjectToPlaceWnd(SPR_CURSOR_BUY_LAND, PAL_NONE, HT_RECT, this);
			this->dragging_widget = widget;
			this->LowerWidget(widget);
			this->SetWidgetDirty(widget);
			return;
		}
		if (widget >= WID_AT_VEHICLES && widget < WID_AT_GROUPS) {
			AssetVehicleSelection &vehicles = this->selection.vehicles[widget - WID_AT_VEHICLES];
			vehicles.mode = static_cast<AssetSelectMode>((to_underlying(vehicles.mode) + 1) % to_underlying(AssetSelectMode::End));
			this->Recalculate();
			return;
		}
		if (widget >= WID_AT_GROUPS && widget < WID_AT_DEST) {
			ShowDropDownList(this, this->BuildGroupList(widget), -1, widget, 0, DropDownOption::Persist);
			return;
		}

		switch (widget) {
			case WID_AT_FOUND:
				this->query_widget = widget;
				ShowQueryString({}, STR_COMPANY_VIEW_FOUND_QUERY_CAPTION, 30, this, CS_NUMERAL, {});
				break;

			case WID_AT_CHILDREN: {
				auto it = this->child_scroll->GetScrolledItemFromWidget(this->subsidiaries, pt.y, this, widget, WidgetDimensions::scaled.framerect.top);
				if (it != this->subsidiaries.end() && IsInShareGroup(this->GetCompany(), *it)) ShowCompany(*it);
				break;
			}

			case WID_AT_DEST: {
				DropDownList list;
				for (const Company *c : Company::Iterate()) {
					if (c->index == this->GetCompany()) continue;
					list.push_back(MakeDropDownListIconItem(GetSpriteSize(SPR_COMPANY_ICON), SPR_COMPANY_ICON, GetCompanyPalette(c->index),
							GetString(STR_SHARES_DROPDOWN_COMPANY, c->index, c->index), static_cast<int>(c->index.base())));
				}
				ShowDropDownList(this, std::move(list), this->dest.base(), widget);
				break;
			}

			case WID_AT_AMOUNT:
			case WID_AT_DEBT: {
				this->query_widget = widget;
				const Money value = widget == WID_AT_DEBT ? this->debt : this->tab == WID_AT_TAB_SPINOFF ? this->capital : this->price;
				ShowQueryString(fmt::format("{}", static_cast<int64_t>(value * GetCurrency().rate)),
						widget == WID_AT_DEBT ? STR_ASSET_QUERY_DEBT : STR_ASSET_QUERY_AMOUNT, 20, this, CS_NUMERAL, QueryStringFlag::AcceptUnchanged);
				break;
			}

			case WID_AT_EXECUTE:
				this->StopDragging();
				this->Recalculate();
				if (this->PlanRefusal() != STR_NULL) break;
				ShowQuery(GetEncodedString(STR_ASSET_CAPTION, this->GetCompany()),
						GetEncodedString(STR_ASSET_CONFIRM, this->plan.tiles.size(), std::ranges::count_if(this->plan.stations, &AssetStation::moves), this->plan.vehicles.size(), this->plan.debt),
						this, [](Window *w, bool confirmed) {
					if (confirmed) static_cast<AssetTransferWindow *>(w)->Post();
				});
				break;

			case WID_AT_CLEAR: {
				this->StopDragging();
				const bool fill_gaps = this->selection.fill_gaps;
				this->selection = {};
				this->selection.fill_gaps = fill_gaps;
				this->Recalculate();
				break;
			}

			case WID_AT_FILL_GAPS:
				this->selection.fill_gaps = !this->selection.fill_gaps;
				this->Recalculate();
				break;

			case WID_AT_SECTIONS:
				this->StopDragging();
				this->sections = FindAssetSections(this->GetCompany());
				/* What was chosen before and is no longer listed cannot be unticked, so it is dropped. */
				std::erase_if(this->selection.sections, [&](const AssetSection &chosen) {
					return std::ranges::none_of(this->sections, [&](const AssetTrackSection &s) { return s.section == chosen; });
				});
				this->Recalculate();
				ShowDropDownList(this, this->BuildSectionList(), -1, widget, 0, DropDownOption::Persist);
				break;

			case WID_AT_LIST: {
				auto it = this->vscroll->GetScrolledItemFromWidget(this->rows, pt.y, this, WID_AT_LIST, WidgetDimensions::scaled.framerect.top);
				this->StopDragging();
				this->offer = it == this->rows.end() || it->offer == this->offer ? 0 : it->offer;
				this->Recalculate();
				break;
			}

			case WID_AT_ACCEPT:
				if (this->offer == 0) break;
				this->Recalculate();
				if (this->PlanRefusal() != STR_NULL) break;
				{
					auto it = std::ranges::find(_share_state.asset_offers, this->offer, &AssetOffer::id);
					if (it == _share_state.asset_offers.end() || it->buyer != this->GetCompany()) break;
					this->confirmed_payment = this->plan.receiver_payment;
					ShowQuery(GetEncodedString(STR_ASSET_CAPTION, this->GetCompany()), GetEncodedString(STR_ASSET_CONFIRM_ACCEPT, it->seller, it->price, it->debt),
							this, [](Window *w, bool confirmed) {
						AssetTransferWindow *window = static_cast<AssetTransferWindow *>(w);
						if (confirmed && window->IsCurrent() && window->offer != 0 && window->PlanRefusal() == STR_NULL) {
							Command<Commands::AssetOfferRespond>::Post(STR_ERROR_CAN_T_TRANSFER_ASSETS, window->offer, ShareOfferAction::Accept, window->confirmed_payment);
						}
					});
				}
				break;

			case WID_AT_REJECT:
			case WID_AT_CANCEL:
				if (this->offer == 0) break;
				Command<Commands::AssetOfferRespond>::Post(STR_ERROR_CAN_T_TRANSFER_ASSETS, this->offer,
						widget == WID_AT_REJECT ? ShareOfferAction::Reject : ShareOfferAction::Cancel, Money{0});
				break;
		}
	}

	/** Send the command for the current selection. */
	void Post()
	{
		if (!this->IsCurrent() || this->PlanRefusal() != STR_NULL) return;
		if (this->tab == WID_AT_TAB_SPINOFF) {
			Command<Commands::AssetSpinoff>::Post(STR_ERROR_CAN_T_TRANSFER_ASSETS, this->capital, this->debt, this->GetSelection());
		} else if (this->tab == WID_AT_TAB_TRANSFER && Company::IsValidID(this->dest)) {
			Command<Commands::AssetTransfer>::Post(STR_ERROR_CAN_T_TRANSFER_ASSETS, this->dest, this->price, this->debt, this->selection);
		}
	}

	/** The groups of a department as a list to tick, filling #dropdown_groups along the way. */
	DropDownList BuildGroupList(WidgetID widget)
	{
		const AssetDepartment d = static_cast<AssetDepartment>(widget - WID_AT_GROUPS);
		const VehicleType type = d == AssetDepartment::Rail ? VehicleType::Train : d == AssetDepartment::Water ? VehicleType::Ship :
				d == AssetDepartment::Air ? VehicleType::Aircraft : VehicleType::Road;
		const AssetVehicleSelection &chosen = this->selection.Vehicles(d);

		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(chosen.ungrouped, GetString(STR_ASSET_UNGROUPED), 0));
		this->dropdown_groups.clear();

		std::vector<std::pair<const Group *, uint>> todo; // Group and depth, the next one last.
		auto push_children = [&](GroupID parent, uint depth) {
			std::vector<const Group *> children;
			for (const Group *g : Group::Iterate()) {
				if (g->owner == this->GetCompany() && g->vehicle_type == type && g->parent == parent) children.push_back(g);
			}
			std::ranges::sort(children, std::greater{}, [](const Group *g) { return g->number; });
			for (const Group *g : children) todo.emplace_back(g, depth);
		};
		push_children(GroupID::Invalid(), 0);
		while (!todo.empty() && this->dropdown_groups.size() < MAX_ASSET_GROUPS) {
			const auto [g, depth] = todo.back();
			todo.pop_back();
			const bool ticked = std::ranges::find(chosen.groups, g->index) != chosen.groups.end();
			const bool below_ticked = std::ranges::any_of(chosen.groups, [&](GroupID id) { return id != g->index && GroupIsInGroup(g->index, id); });
			this->dropdown_groups.push_back(g->index);
			list.push_back(MakeDropDownListCheckedItem(ticked || below_ticked, GetString(STR_GROUP_NAME, g->index),
					static_cast<int>(this->dropdown_groups.size()), below_ticked, below_ticked, depth));
			if (depth < 100) push_children(g->index, depth + 1);
		}
		return list;
	}

	/** The selection as the current tab uses it: sections are only chosen for companies which exist. */
	AssetSelection GetSelection() const
	{
		AssetSelection result = this->selection;
		if (this->tab == WID_AT_TAB_SPINOFF) result.sections.clear();
		return result;
	}

	/** Sections are handed over for nothing unless a price is entered. Selecting anything else brings the price back. */
	void UpdateSectionPrice()
	{
		const bool only = !this->selection.sections.empty() &&
				std::ranges::all_of(this->selection.land, [](const AssetLandSelection &land) { return land.mode == AssetSelectMode::None; }) &&
				std::ranges::all_of(this->selection.vehicles, [](const AssetVehicleSelection &v) { return v.mode == AssetSelectMode::None; });
		if (only && !this->sections_only) {
			this->price_before = this->price;
			this->price = 0;
		} else if (!only && this->sections_only && this->price_before.has_value()) {
			this->price = *this->price_before;
		}
		this->sections_only = only;
	}

	/** Whether nothing has been selected yet, so that the receiver can still be chosen freely. */
	bool IsSelectionEmpty() const
	{
		return this->selection.sections.empty() &&
				std::ranges::all_of(this->selection.land, [](const AssetLandSelection &land) { return land.mode == AssetSelectMode::None; }) &&
				std::ranges::all_of(this->selection.vehicles, [](const AssetVehicleSelection &v) { return v.mode == AssetSelectMode::None; });
	}

	/**
	 * The sections of the last check as a list to tick. Those next to another company than the one which already gets
	 * something cannot be chosen.
	 */
	DropDownList BuildSectionList() const
	{
		DropDownList list;
		for (size_t i = 0; i < this->sections.size() && i < MAX_LISTED_SECTIONS; i++) {
			const AssetTrackSection &s = this->sections[i];
			const bool ticked = std::ranges::find(this->selection.sections, s.section) != this->selection.sections.end();
			const bool other = !this->IsSelectionEmpty() && Company::IsValidID(this->dest) && this->dest != s.company;
			const StringID name = s.section.department == AssetDepartment::Rail ? STR_ASSET_SECTION_RAIL : STR_ASSET_SECTION_TRAM;
			list.push_back(MakeDropDownListCheckedItem(ticked, GetString(name, s.company, s.size, TileX(s.section.tile), TileY(s.section.tile)),
					static_cast<int>(i), other && !ticked, other));
		}
		if (list.empty()) list.push_back(MakeDropDownListStringItem(STR_ASSET_SECTIONS_NONE, -1, true));
		if (this->sections.size() > MAX_LISTED_SECTIONS) {
			list.push_back(MakeDropDownListStringItem(GetString(STR_ASSET_SECTIONS_MORE, this->sections.size() - MAX_LISTED_SECTIONS), -1, true));
		}
		return list;
	}

	void OnDropdownSelect(WidgetID widget, int index, [[maybe_unused]] int click_result) override
	{
		if (!this->IsCurrent() || index < 0) return;
		if (widget == WID_AT_SECTIONS) {
			if (static_cast<size_t>(index) >= this->sections.size()) return;
			const AssetTrackSection &s = this->sections[index];
			if (std::erase(this->selection.sections, s.section) == 0) {
				if (this->selection.sections.size() >= MAX_ASSET_SECTIONS) return;
				if (Company::IsValidID(s.company)) this->dest = s.company;
				this->selection.sections.push_back(s.section);
				ScrollMainWindowToTile(s.section.tile);
			}
			this->Recalculate();
			ReplaceDropDownList(this, this->BuildSectionList(), -1);
			return;
		}
		if (widget == WID_AT_DEST) {
			this->dest = static_cast<CompanyID>(static_cast<uint8_t>(index));
			this->Recalculate();
			return;
		}
		if (widget < WID_AT_GROUPS || widget >= WID_AT_DEST) return;
		AssetVehicleSelection &chosen = this->selection.vehicles[widget - WID_AT_GROUPS];
		if (index == 0) {
			chosen.ungrouped = !chosen.ungrouped;
		} else if (index <= static_cast<int>(this->dropdown_groups.size())) {
			const GroupID id = this->dropdown_groups[index - 1];
			if (std::erase(chosen.groups, id) == 0) chosen.groups.push_back(id);
		}
		this->Recalculate();
		/* Change the list where it is: a list opened anew takes the item under the cursor as chosen again. */
		ReplaceDropDownList(this, this->BuildGroupList(widget), -1);
	}

	void OnQueryTextFinished(std::optional<std::string> str) override
	{
		if (!this->IsCurrent() || !str.has_value()) return;
		const auto value = ParseInteger<uint64_t>(*str, 10, true);
		if (!value.has_value() && this->query_widget != WID_AT_FOUND) return;
		const Money entered = Money{static_cast<int64_t>(std::min<uint64_t>(value.value_or(0) / std::max<uint16_t>(GetCurrency().rate, 1), INT64_MAX))};
		if (this->query_widget == WID_AT_FOUND) {
			if (entered <= 0 || entered > GetShareFunds(this->GetCompany())) {
				ShowErrorMessage(GetEncodedString(STR_ERROR_CAN_T_FOUND_SUBSIDIARY), GetEncodedString(STR_ASSET_NO_FUNDS), WarningLevel::Info);
				return;
			}
			Command<Commands::ShareFoundSubsidiary>::Post(STR_ERROR_CAN_T_FOUND_SUBSIDIARY, entered);
			return;
		}
		if (this->query_widget == WID_AT_DEBT) {
			/* At most the loan there is, in the steps in which loans are taken. */
			const Money most = std::min(entered, Company::Get(this->GetCompany())->current_loan);
			this->debt = most - most % LOAN_INTERVAL;
		} else if (this->tab == WID_AT_TAB_SPINOFF) {
			this->capital = entered;
		} else {
			this->price = entered;
			this->price_before.reset();
		}
		this->Recalculate();
	}

	void OnPlaceObject([[maybe_unused]] Point pt, TileIndex tile) override
	{
		VpStartPlaceSizing(tile, VPM_X_AND_Y, DDSP_SELECT_ASSET);
		SetSelectionRed(this->subtracting);
	}

	void OnPlaceDrag(ViewportPlaceMethod select_method, [[maybe_unused]] ViewportDragDropSelectionProcess select_proc, [[maybe_unused]] Point pt) override
	{
		VpSelectTilesWithMethod(pt.x, pt.y, select_method);
	}

	void OnPlaceMouseUp([[maybe_unused]] ViewportPlaceMethod select_method, ViewportDragDropSelectionProcess select_proc, [[maybe_unused]] Point pt, TileIndex start_tile, TileIndex end_tile) override
	{
		if (pt.x == -1 || select_proc != DDSP_SELECT_ASSET) return;
		AssetLandSelection &land = this->selection.Land(this->picking);
		if (land.mode != AssetSelectMode::Some) {
			/* Taking an area out of everything starts from the whole map. */
			land.areas.clear();
			if (land.mode == AssetSelectMode::All) land.areas.push_back({TileIndex{0}, TileIndex{Map::Size() - 1}, false});
			land.mode = AssetSelectMode::Some;
		}
		if (land.areas.size() >= MAX_ASSET_RECTS) {
			ShowErrorMessage(GetEncodedString(STR_ERROR_ASSET_TOO_MANY_AREAS), {}, WarningLevel::Info);
			return;
		}
		land.areas.push_back({start_tile, end_tile, this->subtracting});
		this->Recalculate();
	}

	void OnPlaceObjectAbort() override
	{
		if (this->dragging_widget == -1) return;
		this->RaiseWidget(this->dragging_widget);
		this->SetWidgetDirty(this->dragging_widget);
		this->dragging_widget = -1;
	}

	void OnResize() override
	{
		if (this->IsShaded()) return;
		if (this->tab == WID_AT_TAB_FOUND) {
			this->child_scroll->SetCapacityFromWidget(this, WID_AT_CHILDREN, WidgetDimensions::scaled.framerect.Vertical());
		} else if (this->tab == WID_AT_TAB_OFFERS) {
			this->vscroll->SetCapacityFromWidget(this, WID_AT_LIST, WidgetDimensions::scaled.framerect.Vertical());
		}
	}
};

#define ASSET_TEXT_BUTTON(id, tip) NWidget(WWT_TEXTBTN, Colours::Grey, id), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_JUST_STRING, tip)
#define ASSET_LAND_ROW(d, tip) \
	NWidget(NWID_HORIZONTAL), \
		NWidget(WWT_PANEL, Colours::Grey), \
			NWidget(WWT_TEXT, Colours::Invalid, WID_AT_LABEL + d), SetMinimalSize(70, 12), SetFill(1, 0), SetPadding(WidgetDimensions::unscaled.framerect), SetStringTip(STR_JUST_STRING), \
		EndContainer(), \
		ASSET_TEXT_BUTTON(WID_AT_LAND + d, tip), \
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_AT_ADD + d), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_ADD, STR_ASSET_ADD_TOOLTIP), \
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_AT_SUBTRACT + d), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_SUBTRACT, STR_ASSET_SUBTRACT_TOOLTIP)
#define ASSET_LAND_ONLY(d, tip, fill) \
	ASSET_LAND_ROW(d, tip), \
		NWidget(WWT_PANEL, Colours::Grey, WID_AT_FILL + fill), SetFill(1, 1), SetResize(1, 0), EndContainer(), \
		NWidget(WWT_PANEL, Colours::Grey, WID_AT_FILL + fill + 1), SetFill(1, 1), SetResize(1, 0), EndContainer(), \
	EndContainer()
#define ASSET_ROW(d) \
	ASSET_LAND_ROW(d, STR_ASSET_LAND_TOOLTIP), \
		ASSET_TEXT_BUTTON(WID_AT_VEHICLES + d, STR_ASSET_VEHICLES_TOOLTIP), \
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_AT_GROUPS + d), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_GROUPS, STR_ASSET_GROUPS_TOOLTIP), \
	EndContainer()

static constexpr std::initializer_list<NWidgetPart> _nested_asset_transfer_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_AT_CAPTION),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_AT_TAB_FOUND), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_TAB_FOUND, STR_COMPANY_VIEW_FOUND_TOOLTIP),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_AT_TAB_SPINOFF), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_TAB_SPINOFF, STR_ASSET_TAB_SPINOFF_TIP),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_AT_TAB_TRANSFER), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_TAB_TRANSFER, STR_ASSET_TAB_TRANSFER_TIP),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_AT_TAB_OFFERS), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_TAB_OFFERS, STR_ASSET_TAB_OFFERS_TIP),
	EndContainer(),
	NWidget(NWID_SELECTION, Colours::Invalid, WID_AT_BODY),
		NWidget(NWID_VERTICAL),
			NWidget(WWT_PANEL, Colours::Grey),
				NWidget(WWT_TEXT, Colours::Invalid, WID_AT_FUNDS), SetFill(1, 0), SetResize(1, 0), SetPadding(WidgetDimensions::unscaled.framerect), SetStringTip(STR_JUST_STRING),
			EndContainer(),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_AT_FOUND), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_COMPANY_VIEW_FOUND_BUTTON, STR_COMPANY_VIEW_FOUND_TOOLTIP),
			NWidget(WWT_PANEL, Colours::Grey),
				NWidget(WWT_TEXT, Colours::Invalid), SetFill(1, 0), SetResize(1, 0), SetPadding(WidgetDimensions::unscaled.framerect), SetStringTip(STR_ASSET_CHILDREN, STR_ASSET_CHILDREN_TIP),
			EndContainer(),
			NWidget(NWID_HORIZONTAL),
				NWidget(WWT_PANEL, Colours::Grey, WID_AT_CHILDREN), SetToolTip(STR_ASSET_CHILDREN_TIP), SetScrollbar(WID_AT_CHILD_SCROLLBAR), SetResize(1, 1), SetFill(1, 1), EndContainer(),
				NWidget(NWID_VERTICAL),
					NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_AT_CHILD_SCROLLBAR),
					NWidget(WWT_RESIZEBOX, Colours::Grey),
				EndContainer(),
			EndContainer(),
		EndContainer(),
		NWidget(NWID_VERTICAL),
			NWidget(NWID_SELECTION, Colours::Invalid, WID_AT_INPUT),
				NWidget(NWID_VERTICAL),
					NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
						NWidget(WWT_DROPDOWN, Colours::Grey, WID_AT_DEST), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_JUST_STRING, STR_ASSET_DEST_TOOLTIP),
						NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_AT_AMOUNT), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_JUST_STRING, STR_ASSET_AMOUNT_TOOLTIP),
						NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_AT_DEBT), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_JUST_STRING, STR_ASSET_DEBT_TOOLTIP),
					EndContainer(),
					ASSET_ROW(0),
					ASSET_ROW(1),
					ASSET_ROW(2),
					ASSET_LAND_ONLY(6, STR_ASSET_STOPS_TOOLTIP, 0),
					ASSET_ROW(3),
					ASSET_ROW(4),
					ASSET_LAND_ONLY(5, STR_ASSET_LAND_TOOLTIP, 2),
					NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
						NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_AT_FILL_GAPS), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_JUST_STRING, STR_ASSET_FILL_TOOLTIP),
						NWidget(WWT_DROPDOWN, Colours::Grey, WID_AT_SECTIONS), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_SECTIONS, STR_ASSET_SECTIONS_TOOLTIP),
					EndContainer(),
				EndContainer(),
				NWidget(NWID_HORIZONTAL),
					NWidget(WWT_PANEL, Colours::Grey, WID_AT_LIST), SetScrollbar(WID_AT_SCROLLBAR), SetResize(1, 1), SetFill(1, 1), EndContainer(),
					NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_AT_SCROLLBAR),
				EndContainer(),
			EndContainer(),
			NWidget(WWT_PANEL, Colours::Grey, WID_AT_SUMMARY), SetResize(1, 0), EndContainer(),
			NWidget(NWID_HORIZONTAL),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_AT_ACTIONS),
					NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
						NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_AT_EXECUTE), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_JUST_STRING, STR_ASSET_DO_TOOLTIP),
						NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_AT_CLEAR), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_CLEAR, STR_ASSET_CLEAR_TOOLTIP),
					EndContainer(),
					NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
						NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_AT_ACCEPT), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_ACCEPT, STR_ASSET_INCOMING_TIP),
						NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_AT_REJECT), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_REJECT, STR_ASSET_INCOMING_TIP),
						NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_AT_CANCEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ASSET_CANCEL, STR_ASSET_OUTGOING_TIP),
					EndContainer(),
				EndContainer(),
				NWidget(WWT_RESIZEBOX, Colours::Grey),
			EndContainer(),
		EndContainer(),
	EndContainer(),
};

static WindowDesc _asset_transfer_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "asset_transfer", 0, 0,
	WindowClass::AssetTransfer, WindowClass::None,
	{},
	_nested_asset_transfer_widgets
);

/** Open group management for the local company. */
void ShowGroupManagementWindow()
{
	if (!_settings_game.economy.allow_shares || !Company::IsValidID(_local_company)) return;
	AllocateWindowDescFront<AssetTransferWindow>(_asset_transfer_desc, _local_company);
}

/** Tell the local player about an offer of property made to them. */
void AddAssetOfferNews(const AssetOffer &offer)
{
	if (offer.buyer != _local_company) return;
	AddNewsItem(GetEncodedString(STR_NEWS_ASSET_OFFER, offer.seller, offer.price, offer.debt), NewsType::CompanyInfo, NewsStyle::Normal, {});
}
