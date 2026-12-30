/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/**
 * @file share_gui.cpp Windows for trading company shares.
 *
 * The windows only send the share commands. Whether an action is possible is found out by running its command without
 * executing it, so the windows have no rules of their own.
 */

#include "stdafx.h"
#include "command_func.h"
#include "company_base.h"
#include "company_func.h"
#include "company_gui.h"
#include "economy_func.h"
#include "core/backup_type.hpp"
#include "core/string_consumer.hpp"
#include "currency_func.h"
#include "dropdown_func.h"
#include "dropdown_type.h"
#include "news_func.h"
#include "share_base.h"
#include "share_cmd.h"
#include "share_func.h"
#include "share_gui.h"
#include "sprite.h"
#include "string_func.h"
#include "strings_func.h"
#include "gfx_func.h"
#include "palette_func.h"
#include "textbuf_gui.h"
#include "town.h"
#include "window_func.h"
#include "window_gui.h"
#include "zoom_func.h"

#include "widgets/share_widget.h"

#include "table/sprites.h"
#include "table/strings.h"

#include "safeguards.h"

/** Run a share command as the company of this player, without executing it. */
template <Commands Tcmd, typename... Targs>
static CommandCost TestShareCommand(Targs... args)
{
	AutoRestoreBackup cur_company(_current_company, _local_company);
	return Command<Tcmd>::Do({}, args...);
}

/**
 * Whether a button should be usable for a command with this test result. A lack of money is left to the error message
 * of the real attempt, as it depends on the amount and can change at any time.
 */
static bool IsShareActionPossible(const CommandCost &result)
{
	if (result.Succeeded()) return true;
	const StringID error = result.GetErrorMessage();
	return error == STR_ERROR_SHARES_OWN_FUNDS || error == STR_ERROR_SHARES_MARKET_FUNDS ||
			error == STR_ERROR_SHARES_TENDER_FUNDS || error == STR_ERROR_SHARES_TOO_MANY_OFFERS;
}

/** An error message as part of a tooltip, without its colour and leading dots. */
static std::string ShareReasonText(const std::string &message)
{
	std::string text = StrMakeValid(message, {});
	const size_t start = text.find_first_not_of(". ");
	return start == std::string::npos ? std::string{} : text.substr(start);
}

void ButtonReasons::Set(Window *w, WidgetID widget, StringID tip, const std::string &reason)
{
	w->SetWidgetDisabledState(widget, !reason.empty());
	w->GetWidget<NWidgetCore>(widget)->SetToolTip(tip);
	if (reason.empty()) {
		this->reasons.erase(widget);
	} else {
		this->reasons[widget] = ShareReasonText(reason);
	}
}

void ButtonReasons::Set(Window *w, WidgetID widget, StringID tip, StringID reason)
{
	this->Set(w, widget, tip, reason == STR_NULL ? std::string{} : GetString(reason));
	/* A reason which is the tooltip itself needs no second line. */
	if (reason == tip) this->reasons.erase(widget);
}

bool ButtonReasons::ShowTooltip(Window *w, WidgetID widget, TooltipCloseCondition close_cond) const
{
	const auto it = this->reasons.find(widget);
	if (it == this->reasons.end()) return false;
	GuiShowTooltips(w, GetEncodedString(STR_SHARES_TOOLTIP_UNAVAILABLE, w->GetWidget<NWidgetCore>(widget)->GetToolTip(), it->second), close_cond);
	return true;
}

/** Why a command cannot be given now, STR_NULL when it can be. */
static StringID GetShareStrictRefusal(Commands cmd, const CommandCost &test)
{
	const StringID refusal = GetShareCommandRefusal(cmd);
	if (refusal != STR_NULL) return refusal;
	if (test.Succeeded()) return STR_NULL;
	const StringID error = test.GetErrorMessage();
	return error == STR_NULL || error == INVALID_STRING_ID ? STR_SHARES_REASON_UNAVAILABLE : error;
}

/**
 * Why a button which gives a command cannot be used, STR_NULL when it can be. See #IsShareActionPossible.
 * @param cmd The command.
 * @param test Result of testing it.
 * @param not_enough What to say when there are not enough shares.
 */
static StringID GetShareButtonRefusal(Commands cmd, const CommandCost &test, StringID not_enough = STR_SHARES_REASON_UNAVAILABLE)
{
	const StringID refusal = GetShareCommandRefusal(cmd);
	if (refusal != STR_NULL) return refusal;
	if (IsShareActionPossible(test)) return STR_NULL;
	const StringID reason = GetShareStrictRefusal(cmd, test);
	return reason == STR_ERROR_SHARES_NOT_ENOUGH ? not_enough : reason;
}

/** Text of an amount of money as the player would type it, in the selected currency. */
static std::string ShareAmountText(Money amount)
{
	return fmt::format("{}", static_cast<int64_t>(amount) * GetCurrency().rate);
}

/** Read an amount of money which was typed in the selected currency. */
static std::optional<Money> ParseShareAmount(std::string_view str)
{
	auto value = ParseInteger<uint64_t>(str, 10, true);
	if (!value.has_value()) return std::nullopt;
	return Money{static_cast<int64_t>(std::min<uint64_t>(*value / std::max<uint16_t>(GetCurrency().rate, 1), INT64_MAX))};
}

/** Read a number of shares. More than a company has is limited, so that the command reports a lack of shares. */
static std::optional<uint32_t> ParseShareCount(std::string_view str)
{
	auto value = ParseInteger<uint64_t>(str, 10, true);
	if (!value.has_value()) return std::nullopt;
	return static_cast<uint32_t>(std::min<uint64_t>(*value, SHARES_MAX_ISSUED));
}

/** A share of a whole, in hundredths of a percent. */
static uint GetSharePercent(uint64_t shares, uint32_t issued)
{
	return issued == 0 ? 0 : static_cast<uint>(shares * 10000 / issued);
}

/** Number of shares the windows suggest to trade: one hundredth of the company. */
static uint32_t GetShareTradeBlock(const Company *c)
{
	return std::max<uint32_t>(c->shares.Issued() / 100, 1);
}

/**
 * Ask the shareholders to agree to a money transfer of the company of this player, or withdraw that with an amount
 * of 0. A player of a parent company brings its agreement along.
 * @param dest Company to receive the money.
 * @param amount The money.
 */
void PostShareMoneyRequest(CompanyID dest, Money amount)
{
	if (IsShareParentPlayer(GetShareHome(), _local_company)) {
		Command<Commands::ShareMoneyRequestAsParent>::Post(STR_ERROR_CAN_T_GIVE_MONEY, dest, amount);
	} else {
		Command<Commands::ShareMoneyRequest>::Post(STR_ERROR_CAN_T_GIVE_MONEY, dest, amount);
	}
}

/** Height of a row with a company icon and a text. */
static uint GetShareRowHeight()
{
	return std::max<uint>(GetSpriteSize(SPR_COMPANY_ICON).height, GetCharacterHeight(FontSize::Normal)) + WidgetDimensions::scaled.vsep_normal;
}

/** Number of lines of the information about a company. */
static constexpr uint SHARE_INFO_LINES = 13;

/** Shares of a company the market still takes this month; going public sets the rate which this follows from. */
static uint32_t GetShareWindowIntakeRoom(const Company *c)
{
	return c->shares_public ? GetShareIntakeRoom(c) : GetShareIntakeRoom(c, SHARE_LISTING_DIVIDEND * SHARE_DIVIDEND_UNITS);
}

/** Window with the shares of one company. */
struct CompanySharesWindow : public Window {
	Scrollbar *vscroll = nullptr;            ///< Scrollbar of the list of holders.
	WidgetID query_widget = -1;              ///< Button which opened the query window.
	CompanyID offer_buyer = CompanyID::Invalid(); ///< Company chosen as buyer of a bilateral offer.
	uint32_t offer_removals = 0;                  ///< #GetShareRemovalCount when the buyer was chosen.
	ButtonReasons reasons;                   ///< Why buttons are disabled.
	std::function<void()> confirmed_action;  ///< Command to send when the player agrees in the confirmation window.

	CompanySharesWindow(WindowDesc &desc, WindowNumber window_number) : Window(desc)
	{
		ResetSharePropertyDisplay();
		this->CreateNestedTree();
		this->vscroll = this->GetScrollbar(WID_CS_SCROLLBAR);
		this->FinishInitNested(window_number);
		this->owner = static_cast<CompanyID>(this->window_number);
		this->OnInvalidateData();
	}

	CompanyID GetCompany() const
	{
		return static_cast<CompanyID>(this->window_number);
	}

	/** Holders of the company, the biggest ones first. */
	std::vector<ShareHolding> GetHolders() const
	{
		const Company *c = Company::GetIfValid(this->GetCompany());
		if (c == nullptr) return {};
		std::vector<ShareHolding> holders = c->shares.Holdings();
		std::ranges::stable_sort(holders, std::greater{}, &ShareHolding::shares);
		return holders;
	}

	/** Whether this is the company of the player, and it has not gone public yet. */
	bool IsPublishButton() const
	{
		const Company *c = Company::GetIfValid(this->GetCompany());
		return c != nullptr && c->index == _local_company && !c->shares_public;
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		switch (widget) {
			case WID_CS_CAPTION:
				return GetString(STR_SHARES_CAPTION, this->GetCompany(), this->GetCompany());

			case WID_CS_HOLDERS_HEADER:
				return GetString(STR_SHARES_HOLDERS, this->GetHolders().size());

			case WID_CS_SELL:
				return GetString(this->IsPublishButton() ? STR_SHARES_PUBLISH_BUTTON : STR_SHARES_SELL_BUTTON);

			default:
				return this->Window::GetWidgetString(widget, stringid);
		}
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		switch (widget) {
			case WID_CS_INFO: {
				const uint64_t max_value = GetParamMaxValue(1000000000000);
				const uint64_t max_shares = GetParamMaxValue(10000000);
				uint width = GetStringBoundingBox(GetString(STR_SHARES_OWN, max_shares, max_value)).width;
				width = std::max(width, GetStringBoundingBox(GetString(STR_SHARES_PRICE, max_value, max_shares, max_shares)).width);
				width = std::max(width, GetStringBoundingBox(GetString(STR_SHARES_VALUATION, max_value, max_value)).width);
				width = std::max(width, GetStringBoundingBox(STR_SHARES_NOTE_NO_DIRECT_TRADE).width);
				size.width = std::max(size.width, width + WidgetDimensions::scaled.framerect.Horizontal());
				size.height = GetCharacterHeight(FontSize::Normal) * SHARE_INFO_LINES + WidgetDimensions::scaled.framerect.Vertical();
				break;
			}

			case WID_CS_HOLDERS:
				resize.height = fill.height = GetShareRowHeight();
				size.height = resize.height * 6 + WidgetDimensions::scaled.framerect.Vertical();
				break;
		}
	}

	/** Draw the information about the company, line by line. */
	void DrawInfo(const Rect &r, const Company *c) const
	{
		int y = r.top;
		auto line = [&](const std::string &text) {
			DrawString(r.left, r.right, y, text);
			y += GetCharacterHeight(FontSize::Normal);
		};

		const uint32_t market_shares = c->shares.Get(SHARE_HOLDER_MARKET);
		const uint32_t issued = c->shares.Issued();
		const CompanyID parent = GetParentCompany(c->index);

		/* The target of the dividend rate tells where the price is going, so only the company itself sees it. */
		if (c->index == _local_company) {
			line(GetString(c->shares_public ? STR_SHARES_STATE_PUBLIC : STR_SHARES_STATE_PRIVATE, c->dividend_rate, c->dividend_paid / (SHARE_DIVIDEND_UNITS / 100), 2));
		} else {
			line(GetString(c->shares_public ? STR_SHARES_STATE_PUBLIC_PAID : STR_SHARES_STATE_PRIVATE_PAID, c->dividend_paid / (SHARE_DIVIDEND_UNITS / 100), 2));
		}
		line(parent == CompanyID::Invalid() ? GetString(STR_SHARES_PARENT_NONE) : GetString(STR_SHARES_PARENT, parent));
		line(GetString(STR_SHARES_PRICE, GetSharePrice(c, 100), market_shares, issued));
		if (const int64_t momentum = GetShareMomentum(c); momentum != 0) {
			const int64_t percent = momentum * 100 / static_cast<int64_t>(issued);
			if (percent != 0) line(GetString(percent > 0 ? STR_SHARES_MOMENTUM_BUYING : STR_SHARES_MOMENTUM_SELLING, std::abs(percent)));
		}
		line(GetString(STR_SHARES_VALUATION, GetShareValuation(c), GetShareExpectedProfit(c)));

		const uint32_t buyable = std::min(market_shares, GetShareTradeBlock(c));
		const uint32_t room = GetShareWindowIntakeRoom(c);
		const uint32_t sellable = std::min({issued - market_shares, GetShareTradeBlock(c), room});
		/* Shares of a private company cannot be traded by others. */
		const bool own = c->index == _local_company;
		if (c->shares_public || (own && market_shares != 0)) {
			line(buyable == 0 ? GetString(STR_SHARES_MARKET_BUY_NONE) :
					GetString(STR_SHARES_MARKET_BUY_PRICE, buyable, GetShareBuyTotal(c, _local_company, buyable).value_or(GetShareBuyCost(c, buyable))));
		}
		if (c->shares_public || own) {
			/* The price can depend on who sells, so quote for the shares of this player where there are some. */
			const uint32_t held = Company::IsValidID(_local_company) ? std::min(c->shares.Get(_local_company), sellable) : 0;
			if (issued == market_shares) {
				line(GetString(STR_SHARES_MARKET_SELL_NONE));
			} else if (sellable != 0) {
				line(GetString(STR_SHARES_MARKET_SELL_PRICE, held != 0 ? held : sellable, GetShareSaleProceeds(c, _local_company, held != 0 ? held : sellable)));
			}
			line(GetString(STR_SHARES_INTAKE_LEFT, room));
		}
		if (c->shares_public) {
			line(GetString(STR_SHARES_PRIVATISATION_PRICE, GetShareMinimumPrivatisationPrice(c, market_shares)));
		}
		const uint32_t issuable = std::min(GetShareTradeBlock(c), room);
		if (c->shares_public && own && issuable != 0 && SHARES_MAX_ISSUED - issued >= issuable) {
			line(GetString(STR_SHARES_ISSUE_PRICE, issuable, GetShareIssueProceeds(c, issuable)));
		}
		if (parent != CompanyID::Invalid() && c->share_issue_approver == parent && c->share_issue_approved != 0) {
			line(GetString(STR_SHARES_NOTE_ISSUE_APPROVED, c->share_issue_approved));
		}
		line(GetString(STR_SHARES_MARKET_CASH, _share_state.market_cash));

		if (!Company::IsValidID(_local_company)) {
			line(GetString(STR_SHARES_NOTE_SPECTATOR));
			return;
		}

		line(GetString(STR_SHARES_OWN, c->shares.Get(_local_company), GetShareFunds(_local_company)));
		if (!_settings_game.economy.give_money) line(GetString(STR_SHARES_NOTE_NO_DIRECT_TRADE));
		if (this->IsPublishButton() && c->age_years < _settings_game.economy.min_years_for_shares) {
			line(GetString(STR_SHARES_NOTE_AGE, _settings_game.economy.min_years_for_shares, c->age_years));
		}
		if (!c->shares_public && market_shares != 0) line(GetString(STR_SHARES_NOTE_PRIVATE_MARKET));
	}

	void DrawHolders(const Rect &r) const
	{
		const std::vector<ShareHolding> holders = this->GetHolders();
		const uint line_height = GetShareRowHeight();
		const Dimension icon = GetSpriteSize(SPR_COMPANY_ICON);
		const bool rtl = _current_text_dir == TD_RTL;

		const Company *company = Company::GetIfValid(this->GetCompany());
		const uint32_t issued = company == nullptr ? 0 : company->shares.Issued();
		uint amount_width = GetStringBoundingBox(GetString(STR_SHARES_HOLDER_AMOUNT, GetParamMaxValue(std::max<uint32_t>(issued, SHARES_INITIAL)), GetParamMaxValue(10000), 2)).width;
		const Rect amount = r.WithWidth(amount_width, !rtl);
		const Rect name = r.Indent(amount_width + WidgetDimensions::scaled.hsep_wide, !rtl);
		const Rect text = name.Indent(icon.width + WidgetDimensions::scaled.hsep_wide, rtl);

		int y = r.top;
		for (size_t i = this->vscroll->GetPosition(); i < holders.size() && i < static_cast<size_t>(this->vscroll->GetPosition() + this->vscroll->GetCapacity()); i++) {
			const ShareHolding &h = holders[i];
			const int text_y = y + (line_height - GetCharacterHeight(FontSize::Normal)) / 2;
			if (h.holder == SHARE_HOLDER_MARKET) {
				DrawString(text.left, text.right, text_y, STR_SHARES_HOLDER_MARKET);
			} else {
				DrawCompanyIcon(h.holder, name.WithWidth(icon.width, rtl).left, y + (line_height - icon.height) / 2);
				DrawString(text.left, text.right, text_y, GetString(STR_SHARES_HOLDER_COMPANY, h.holder, h.holder));
			}
			DrawString(amount.left, amount.right, text_y, GetString(STR_SHARES_HOLDER_AMOUNT, h.shares, GetSharePercent(h.shares, issued), 2), TextColour::FromString, AlignmentH::End);
			y += line_height;
		}
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		const Company *c = Company::GetIfValid(this->GetCompany());
		if (c == nullptr) return;

		switch (widget) {
			case WID_CS_INFO:
				this->DrawInfo(r.Shrink(WidgetDimensions::scaled.framerect), c);
				break;

			case WID_CS_HOLDERS:
				this->DrawHolders(r.Shrink(WidgetDimensions::scaled.framerect));
				break;
		}
	}

	/** Why this company cannot go public by selling some of its shares, empty when it can. */
	static std::string PublishReason(const Company *c)
	{
		const uint32_t shares = c->shares.Get(SHARE_HOLDER_MARKET) != 0 ? 0 : 1;
		const StringID reason = GetShareButtonRefusal(Commands::SharePublish,
				TestShareCommand<Commands::SharePublish>(shares, Money{0}), STR_SHARES_REASON_NO_OWN_SHARES);
		if (reason == STR_NULL) return {};
		if (reason == STR_ERROR_PROTECTED) return GetString(STR_SHARES_NOTE_AGE, _settings_game.economy.min_years_for_shares, c->age_years);
		return GetString(reason);
	}

	/** Enable the buttons whose commands can be used now, and remember why the others cannot be. */
	void UpdateButtons()
	{
		const Company *c = Company::GetIfValid(this->GetCompany());
		const bool publish = this->IsPublishButton();
		auto set = [this](WidgetID widget, StringID tip, StringID reason) { this->reasons.Set(this, widget, tip, reason); };
		const StringID sell_tip = publish ? STR_SHARES_PUBLISH_TOOLTIP : STR_SHARES_SELL_TOOLTIP;

		if (c == nullptr || !Company::IsValidID(_local_company) || !_settings_game.economy.allow_shares) {
			const std::pair<WidgetID, StringID> buttons[] = {
				{WID_CS_BUY, STR_SHARES_BUY_TOOLTIP}, {WID_CS_SELL, sell_tip}, {WID_CS_TENDER, STR_SHARES_TENDER_TOOLTIP},
				{WID_CS_TENDER_PRIVATE, STR_SHARES_TENDER_PRIVATE_TOOLTIP}, {WID_CS_OFFER, STR_SHARES_OFFER_TOOLTIP},
				{WID_CS_DIVIDEND, STR_SHARES_DIVIDEND_TOOLTIP}, {WID_CS_ISSUE, STR_SHARES_ISSUE_TOOLTIP},
				{WID_CS_ISSUE_SELF, STR_SHARES_ISSUE_SELF_TOOLTIP}, {WID_CS_ISSUE_PARENT, STR_SHARES_ISSUE_PARENT_TOOLTIP},
				{WID_CS_ISSUE_APPROVE, STR_SHARES_ISSUE_APPROVE_TOOLTIP},
			};
			const StringID why = _settings_game.economy.allow_shares ? STR_SHARES_NOTE_SPECTATOR : STR_SHARES_REASON_UNAVAILABLE;
			for (const auto &[widget, tip] : buttons) set(widget, tip, why);
			return;
		}

		const CompanyID target = c->index;
		const bool own = target == _local_company;

		set(WID_CS_BUY, STR_SHARES_BUY_TOOLTIP, GetShareButtonRefusal(Commands::ShareMarketTrade,
				TestShareCommand<Commands::ShareMarketTrade>(target, true, uint32_t{1}, Money{INT64_MAX}), STR_SHARES_REASON_MARKET_EMPTY));
		if (publish) {
			this->reasons.Set(this, WID_CS_SELL, sell_tip, PublishReason(c));
		} else {
			set(WID_CS_SELL, sell_tip, GetShareButtonRefusal(Commands::ShareMarketTrade,
					TestShareCommand<Commands::ShareMarketTrade>(target, false, uint32_t{1}, Money{0}), STR_SHARES_REASON_NOTHING_HELD));
		}
		set(WID_CS_TENDER, STR_SHARES_TENDER_TOOLTIP, GetShareButtonRefusal(Commands::ShareTenderCreate,
				TestShareCommand<Commands::ShareTenderCreate>(target, Money{1}, false)));
		set(WID_CS_TENDER_PRIVATE, STR_SHARES_TENDER_PRIVATE_TOOLTIP, GetShareButtonRefusal(Commands::ShareTenderCreate,
				TestShareCommand<Commands::ShareTenderCreate>(target, Money{SHARE_MAX_TENDER_PRICE}, true)));

		StringID offer = STR_SHARES_REASON_UNAVAILABLE;
		for (const Company *other : Company::Iterate()) {
			if (other->index == _local_company) continue;
			/* A company which may not give property away must ask at least this. */
			offer = GetShareButtonRefusal(Commands::ShareOfferCreate,
					TestShareCommand<Commands::ShareOfferCreate>(other->index, target, uint32_t{1}, GetShareHoldingValue(c, 1)), STR_SHARES_REASON_NOTHING_HELD);
			break;
		}
		set(WID_CS_OFFER, STR_SHARES_OFFER_TOOLTIP, offer);
		set(WID_CS_DIVIDEND, STR_SHARES_DIVIDEND_TOOLTIP, own ? STR_NULL : STR_SHARES_REASON_OWN_ONLY);

		/* A missing approval of the parent is explained by the error message. */
		StringID issue = STR_SHARES_REASON_OWN_ONLY;
		StringID issue_self = STR_SHARES_REASON_OWN_ONLY;
		StringID issue_parent = STR_SHARES_REASON_PARENT_ONLY;
		if (own) {
			const CommandCost market = TestShareCommand<Commands::ShareIssue>(uint32_t{1}, Money{0});
			issue = GetShareButtonRefusal(Commands::ShareIssue, market);
			if (issue == STR_ERROR_SHARES_ISSUE_APPROVAL || issue == STR_ERROR_SHARES_PRICE_LIMIT || issue == STR_ERROR_SHARES_ISSUE_TOO_SMALL) issue = STR_NULL;
			issue_self = GetShareButtonRefusal(Commands::ShareAllot, TestShareCommand<Commands::ShareAllot>(target, uint32_t{1}, Money{0}));
			if (issue_self == STR_ERROR_SHARES_ISSUE_APPROVAL) issue_self = STR_NULL;
		} else {
			issue_parent = GetShareButtonRefusal(Commands::ShareAllot, TestShareCommand<Commands::ShareAllot>(target, uint32_t{1}, Money{INT64_MAX}));
			if (issue_parent == STR_ERROR_SHARES_ISSUE_TOO_SMALL) issue_parent = STR_NULL;
			if (issue_parent == STR_ERROR_SHARES_NOT_PARENT) issue_parent = STR_SHARES_REASON_PARENT_ONLY;
		}
		set(WID_CS_ISSUE, STR_SHARES_ISSUE_TOOLTIP, issue);
		set(WID_CS_ISSUE_SELF, STR_SHARES_ISSUE_SELF_TOOLTIP, issue_self);
		set(WID_CS_ISSUE_PARENT, STR_SHARES_ISSUE_PARENT_TOOLTIP, issue_parent);

		StringID approve = GetShareStrictRefusal(Commands::ShareIssueApprove, TestShareCommand<Commands::ShareIssueApprove>(target, uint32_t{0}));
		if (approve == STR_ERROR_SHARES_NOT_PARENT) approve = STR_SHARES_REASON_PARENT_ONLY;
		set(WID_CS_ISSUE_APPROVE, STR_SHARES_ISSUE_APPROVE_TOOLTIP, approve);
	}

	bool OnTooltip([[maybe_unused]] Point pt, WidgetID widget, TooltipCloseCondition close_cond) override
	{
		return this->reasons.ShowTooltip(this, widget, close_cond);
	}

	void OnPaint() override
	{
		const SharePropertyDisplayScope property;
		this->vscroll->SetCount(this->GetHolders().size());
		this->UpdateButtons();
		this->DrawWidgets();
	}

	void OnResize() override
	{
		this->vscroll->SetCapacityFromWidget(this, WID_CS_HOLDERS, WidgetDimensions::scaled.framerect.Vertical());
	}

	void OnHundredthTick() override
	{
		/* Money and valuations change without anything telling this window. */
		this->SetDirty();
	}

	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		if (!gui_scope) return;
		this->vscroll->SetCount(this->GetHolders().size());
		this->SetDirty();
	}

	/** Ask for a number or an amount of money. */
	void Query(WidgetID widget, StringID caption, const std::string &initial)
	{
		/* Opening the query window cancels an earlier one, which clears the state. So set it afterwards. */
		ShowQueryString(initial, caption, 20, this, CS_NUMERAL, QueryStringFlag::AcceptUnchanged);
		this->query_widget = widget;
	}

	/** Ask whether a trade with these figures is wanted. */
	void Confirm(EncodedString &&message, std::function<void()> action)
	{
		/* The number of a company which is removed meanwhile may be in use by another one when the answer comes. The
		 * same question also means something else to another company. */
		this->confirmed_action = [removed = GetShareRemovalCount(), actor = _local_company, action = std::move(action)]() {
			if (removed == GetShareRemovalCount() && actor == _local_company) action();
		};
		ShowQuery(GetEncodedString(STR_SHARES_CONFIRM_CAPTION), std::move(message), this, [](Window *w, bool confirmed) {
			if (confirmed) static_cast<CompanySharesWindow *>(w)->confirmed_action();
		});
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		const Company *c = Company::GetIfValid(this->GetCompany());
		if (c == nullptr) return;

		switch (widget) {
			case WID_CS_HOLDERS: {
				const auto row = this->vscroll->GetScrolledRowFromWidget(pt.y, this, WID_CS_HOLDERS, WidgetDimensions::scaled.framerect.top);
				const std::vector<ShareHolding> holders = this->GetHolders();
				if (row < 0 || static_cast<size_t>(row) >= holders.size() || holders[row].holder == SHARE_HOLDER_MARKET) break;
				ShowCompanyShares(holders[row].holder);
				break;
			}

			case WID_CS_BUY:
				this->Query(widget, STR_SHARES_QUERY_BUY, fmt::format("{}", std::min(c->shares.Get(SHARE_HOLDER_MARKET), GetShareTradeBlock(c))));
				break;

			case WID_CS_SELL:
				if (this->IsPublishButton()) {
					this->Query(widget, STR_SHARES_QUERY_PUBLISH, c->shares.Get(SHARE_HOLDER_MARKET) != 0 ? "0" : fmt::format("{}", std::min(c->shares.Issued() / 10, GetShareWindowIntakeRoom(c))));
				} else {
					this->Query(widget, STR_SHARES_QUERY_SELL, fmt::format("{}", std::min({c->shares.Get(_local_company), GetShareTradeBlock(c), GetShareIntakeRoom(c)})));
				}
				break;

			case WID_CS_TENDER:
				this->Query(widget, STR_SHARES_QUERY_TENDER, ShareAmountText(std::max<Money>(GetSharePrice(c), 1)));
				break;

			case WID_CS_TENDER_PRIVATE:
				this->Query(widget, STR_SHARES_QUERY_TENDER, ShareAmountText(GetShareMinimumPrivatisationPrice(c, c->shares.Get(SHARE_HOLDER_MARKET))));
				break;

			case WID_CS_DIVIDEND:
				ShowQueryString(fmt::format("{}", c->dividend_rate), STR_SHARES_QUERY_DIVIDEND, 4, this, CS_NUMERAL, QueryStringFlag::AcceptUnchanged);
				this->query_widget = widget;
				break;

			case WID_CS_ISSUE:
				this->Query(widget, STR_SHARES_QUERY_ISSUE, fmt::format("{}", GetShareTradeBlock(c)));
				break;

			case WID_CS_ISSUE_APPROVE:
				this->Query(widget, STR_SHARES_QUERY_ISSUE_APPROVE, fmt::format("{}", c->share_issue_approver == _local_company ? c->share_issue_approved : GetShareTradeBlock(c)));
				break;

			case WID_CS_ISSUE_SELF: {
				/* Suggest what can be sold within a month, as every share of its own lowers the value of the others. */
				uint32_t shares = GetShareWindowIntakeRoom(c);
				if (GetParentCompany(c->index) != CompanyID::Invalid() && c->share_issue_approved != 0) shares = std::min(shares, c->share_issue_approved);
				this->Query(widget, STR_SHARES_QUERY_ISSUE_SELF, fmt::format("{}", shares));
				break;
			}

			case WID_CS_ISSUE_PARENT:
				this->Query(widget, STR_SHARES_QUERY_ISSUE_PARENT, fmt::format("{}", GetShareTradeBlock(c)));
				break;

			case WID_CS_MARKET:
				ShowShareMarket();
				break;

			case WID_CS_OFFERS:
				ShowShareOffers();
				break;

			case WID_CS_OFFER: {
				DropDownList list;
				for (const Company *other : Company::Iterate()) {
					if (other->index == _local_company) continue;
					list.push_back(MakeDropDownListIconItem(GetSpriteSize(SPR_COMPANY_ICON), SPR_COMPANY_ICON, GetCompanyPalette(other->index),
							GetString(STR_SHARES_DROPDOWN_COMPANY, other->index, other->index), other->index.base()));
				}
				if (!list.empty()) ShowDropDownList(this, std::move(list), -1, widget);
				break;
			}
		}
	}

	void OnDropdownSelect(WidgetID widget, int index, [[maybe_unused]] int click_result) override
	{
		if (widget != WID_CS_OFFER) return;

		const Company *c = Company::GetIfValid(this->GetCompany());
		const CompanyID buyer = static_cast<CompanyID>(index);
		if (c == nullptr || !Company::IsValidID(buyer) || !Company::IsValidID(_local_company)) return;

		this->offer_buyer = buyer;
		this->offer_removals = GetShareRemovalCount();

		/* Suggest all shares held, for what they are worth now. */
		const uint32_t held = c->shares.Get(_local_company);
		const std::string shares = fmt::format("{}", held);
		const std::string price = ShareAmountText(GetSharePrice(c, held));
		std::array<QueryEditboxDescription, 2> ed{{
			{shares, STR_SHARES_QUERY_OFFER_SHARES, STR_SHARES_QUERY_OFFER_SHARES, CS_NUMERAL, 11},
			{price, STR_SHARES_QUERY_OFFER_PRICE, STR_SHARES_QUERY_OFFER_PRICE, CS_NUMERAL, 20},
		}};
		ShowQueryString(std::span(ed), STR_SHARES_QUERY_OFFER, this, QueryStringFlag::AcceptUnchanged);
		this->query_widget = widget;
	}

	void OnQueryTextFinished(std::optional<std::string> str1, std::optional<std::string> str2) override
	{
		if (this->query_widget != WID_CS_OFFER || !str1.has_value() || !str2.has_value()) return;
		this->query_widget = -1;
		if (this->offer_removals != GetShareRemovalCount()) return;

		const auto shares = ParseShareCount(*str1);
		const auto price = ParseShareAmount(*str2);
		if (!shares.has_value() || !price.has_value()) return;

		const CompanyID target = this->GetCompany();
		const CompanyID buyer = this->offer_buyer;
		auto post = [buyer, target, n = *shares, amount = *price]() {
			Command<Commands::ShareOfferCreate>::Post(STR_ERROR_CAN_T_OFFER_SHARES, buyer, target, n, amount);
		};

		/* Sending a command which fails only shows why it does. */
		if (!Company::IsValidID(buyer) || TestShareCommand<Commands::ShareOfferCreate>(buyer, target, *shares, *price).Failed()) {
			post();
			return;
		}
		this->Confirm(GetEncodedString(STR_SHARES_CONFIRM_OFFER, *shares, target, target, buyer, buyer, *price), post);
	}

	void OnQueryTextFinished(std::optional<std::string> str) override
	{
		const WidgetID widget = this->query_widget;
		this->query_widget = -1;
		if (!str.has_value()) return;

		const Company *c = Company::GetIfValid(this->GetCompany());
		if (c == nullptr) return;
		const CompanyID target = c->index;

		switch (widget) {
			case WID_CS_BUY: {
				const auto shares = ParseShareCount(*str);
				if (!shares.has_value()) return;
				const CommandCost test = TestShareCommand<Commands::ShareMarketTrade>(target, true, *shares, Money{INT64_MAX});
				if (test.Failed()) {
					Command<Commands::ShareMarketTrade>::Post(STR_ERROR_CAN_T_BUY_SHARES, target, true, *shares, Money{INT64_MAX});
					return;
				}
				/* The shown price is the limit, so the trade fails when the price has risen in the meantime. */
				const Money cost = test.GetCost();
				this->Confirm(GetEncodedString(STR_SHARES_CONFIRM_BUY, *shares, target, target, cost), [target, n = *shares, cost]() {
					Command<Commands::ShareMarketTrade>::Post(STR_ERROR_CAN_T_BUY_SHARES, target, true, n, cost);
				});
				break;
			}

			case WID_CS_SELL: {
				const auto shares = ParseShareCount(*str);
				if (!shares.has_value()) return;
				if (this->IsPublishButton()) {
					const CommandCost test = TestShareCommand<Commands::SharePublish>(*shares, Money{0});
					if (test.Failed()) {
						Command<Commands::SharePublish>::Post(STR_ERROR_CAN_T_GO_PUBLIC, *shares, Money{0});
						return;
					}
					const Money proceeds = -test.GetCost();
					this->Confirm(GetEncodedString(STR_SHARES_CONFIRM_PUBLISH, *shares, proceeds), [n = *shares, proceeds]() {
						Command<Commands::SharePublish>::Post(STR_ERROR_CAN_T_GO_PUBLIC, n, proceeds);
					});
				} else {
					const CommandCost test = TestShareCommand<Commands::ShareMarketTrade>(target, false, *shares, Money{0});
					if (test.Failed()) {
						Command<Commands::ShareMarketTrade>::Post(STR_ERROR_CAN_T_SELL_SHARES, target, false, *shares, Money{0});
						return;
					}
					const Money proceeds = -test.GetCost();
					this->Confirm(GetEncodedString(STR_SHARES_CONFIRM_SELL, *shares, target, target, proceeds), [target, n = *shares, proceeds]() {
						Command<Commands::ShareMarketTrade>::Post(STR_ERROR_CAN_T_SELL_SHARES, target, false, n, proceeds);
					});
				}
				break;
			}

			case WID_CS_TENDER:
			case WID_CS_TENDER_PRIVATE: {
				const auto price = ParseShareAmount(*str);
				if (!price.has_value()) return;
				const bool go_private = widget == WID_CS_TENDER_PRIVATE;
				auto post = [target, amount = *price, go_private]() {
					Command<Commands::ShareTenderCreate>::Post(STR_ERROR_CAN_T_TENDER_SHARES, target, amount, go_private);
				};
				const CommandCost test = TestShareCommand<Commands::ShareTenderCreate>(target, *price, go_private);
				if (test.Failed()) {
					post();
					return;
				}
				this->Confirm(GetEncodedString(go_private ? STR_SHARES_CONFIRM_TENDER_PRIVATE : STR_SHARES_CONFIRM_TENDER, *price, target, target, test.GetCost()), post);
				break;
			}

			case WID_CS_ISSUE: {
				const auto shares = ParseShareCount(*str);
				if (!shares.has_value()) return;
				const CommandCost test = TestShareCommand<Commands::ShareIssue>(*shares, Money{0});
				if (test.Failed()) {
					Command<Commands::ShareIssue>::Post(STR_ERROR_CAN_T_ISSUE_SHARES, *shares, Money{0});
					return;
				}
				const Money proceeds = -test.GetCost();
				this->Confirm(GetEncodedString(STR_SHARES_CONFIRM_ISSUE, *shares, proceeds), [n = *shares, proceeds]() {
					Command<Commands::ShareIssue>::Post(STR_ERROR_CAN_T_ISSUE_SHARES, n, proceeds);
				});
				break;
			}

			case WID_CS_ISSUE_SELF: {
				const auto shares = ParseShareCount(*str);
				if (!shares.has_value()) return;
				if (TestShareCommand<Commands::ShareAllot>(target, *shares, Money{0}).Failed()) {
					Command<Commands::ShareAllot>::Post(STR_ERROR_CAN_T_ISSUE_SHARES, target, *shares, Money{0});
					return;
				}
				const uint32_t drop = GetSharePercent(*shares, c->shares.Issued() + *shares);
				this->Confirm(GetEncodedString(STR_SHARES_CONFIRM_ISSUE_SELF, *shares, drop, 2), [target, n = *shares]() {
					Command<Commands::ShareAllot>::Post(STR_ERROR_CAN_T_ISSUE_SHARES, target, n, Money{0});
				});
				break;
			}

			case WID_CS_ISSUE_PARENT: {
				const auto shares = ParseShareCount(*str);
				if (!shares.has_value()) return;
				const CommandCost test = TestShareCommand<Commands::ShareAllot>(target, *shares, Money{INT64_MAX});
				if (test.Failed()) {
					Command<Commands::ShareAllot>::Post(STR_ERROR_CAN_T_ISSUE_SHARES, target, *shares, Money{INT64_MAX});
					return;
				}
				const Money cost = test.GetCost();
				this->Confirm(GetEncodedString(STR_SHARES_CONFIRM_ISSUE_PARENT, *shares, cost, target), [target, n = *shares, cost]() {
					Command<Commands::ShareAllot>::Post(STR_ERROR_CAN_T_ISSUE_SHARES, target, n, cost);
				});
				break;
			}

			case WID_CS_ISSUE_APPROVE: {
				const auto shares = ParseShareCount(*str);
				if (!shares.has_value()) return;
				Command<Commands::ShareIssueApprove>::Post(STR_ERROR_CAN_T_APPROVE_ISSUE, target, *shares);
				break;
			}

			case WID_CS_DIVIDEND: {
				auto percent = ParseInteger<uint64_t>(*str, 10, true);
				if (!percent.has_value()) return;
				Command<Commands::ShareSetDividend>::Post(STR_ERROR_CAN_T_SET_DIVIDEND, static_cast<uint8_t>(std::min<uint64_t>(*percent, UINT8_MAX)));
				break;
			}

			default:
				break;
		}
	}
};

static constexpr std::initializer_list<NWidgetPart> _nested_company_shares_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_CS_CAPTION),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_DEFSIZEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Grey, WID_CS_INFO), SetResize(1, 0), EndContainer(),
	NWidget(WWT_PANEL, Colours::Grey),
		NWidget(WWT_TEXT, Colours::Invalid, WID_CS_HOLDERS_HEADER), SetPadding(WidgetDimensions::unscaled.framerect), SetFill(1, 0), SetResize(1, 0),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Grey, WID_CS_HOLDERS), SetScrollbar(WID_CS_SCROLLBAR), SetResize(1, 1), SetFill(1, 1), EndContainer(),
		NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_CS_SCROLLBAR),
	EndContainer(),
	NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CS_BUY), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_BUY_BUTTON, STR_SHARES_BUY_TOOLTIP),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CS_SELL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_SELL_BUTTON, STR_SHARES_SELL_TOOLTIP),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CS_TENDER), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_TENDER_BUTTON, STR_SHARES_TENDER_TOOLTIP),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CS_TENDER_PRIVATE), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_TENDER_PRIVATE_BUTTON, STR_SHARES_TENDER_PRIVATE_TOOLTIP),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
			NWidget(WWT_TEXTBTN, Colours::Grey, WID_CS_OFFER), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_OFFER_BUTTON, STR_SHARES_OFFER_TOOLTIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CS_DIVIDEND), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_DIVIDEND_BUTTON, STR_SHARES_DIVIDEND_TOOLTIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CS_MARKET), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_MARKET_BUTTON, STR_SHARES_MARKET_TOOLTIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CS_OFFERS), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_OFFERS_BUTTON, STR_SHARES_OFFERS_TOOLTIP),
		EndContainer(),
		NWidget(WWT_RESIZEBOX, Colours::Grey),
	EndContainer(),
	NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CS_ISSUE), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_ISSUE_BUTTON, STR_SHARES_ISSUE_TOOLTIP),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CS_ISSUE_SELF), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_ISSUE_SELF_BUTTON, STR_SHARES_ISSUE_SELF_TOOLTIP),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CS_ISSUE_PARENT), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_ISSUE_PARENT_BUTTON, STR_SHARES_ISSUE_PARENT_TOOLTIP),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CS_ISSUE_APPROVE), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_ISSUE_APPROVE_BUTTON, STR_SHARES_ISSUE_APPROVE_TOOLTIP),
	EndContainer(),
};

static WindowDesc _company_shares_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "company_shares", 0, 0,
	WindowClass::CompanyShares, WindowClass::None,
	{},
	_nested_company_shares_widgets
);

/**
 * Show the window with the shares of a company, if share trading is enabled.
 * @param company The company.
 */
void ShowCompanyShares(CompanyID company)
{
	if (!_settings_game.economy.allow_shares || !Company::IsValidID(company)) return;

	AllocateWindowDescFront<CompanySharesWindow>(_company_shares_desc, company);
}

/** Window with the share prices of all companies. */
struct ShareMarketWindow : public Window {
	Scrollbar *vscroll = nullptr; ///< Scrollbar of the list of companies.
	uint price_width = 0;         ///< Width of the price column.
	uint float_width = 0;         ///< Width of the column with the shares on the market.
	uint state_width = 0;         ///< Width of the state column.

	ShareMarketWindow(WindowDesc &desc, WindowNumber window_number) : Window(desc)
	{
		ResetSharePropertyDisplay();
		this->CreateNestedTree();
		this->vscroll = this->GetScrollbar(WID_SM_SCROLLBAR);
		this->FinishInitNested(window_number);
		this->OnInvalidateData();
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		const uint64_t max_value = GetParamMaxValue(1000000000000);
		const uint64_t max_shares = GetParamMaxValue(10000000);
		switch (widget) {
			case WID_SM_INFO:
				size.width = std::max(size.width, GetStringBoundingBox(GetString(STR_SHARES_MARKET_INFLOW, max_value)).width + WidgetDimensions::scaled.framerect.Horizontal());
				size.height = GetCharacterHeight(FontSize::Normal) * 2 + WidgetDimensions::scaled.framerect.Vertical();
				break;

			case WID_SM_HEADER:
				size.height = GetCharacterHeight(FontSize::Normal) + WidgetDimensions::scaled.framerect.Vertical();
				break;

			case WID_SM_LIST: {
				const uint gap = WidgetDimensions::scaled.hsep_indent;
				this->price_width = std::max(GetStringBoundingBox(STR_SHARES_COLUMN_PRICE).width,
						GetStringBoundingBox(GetString(STR_SHARES_ROW_PRICE, GetParamMaxValue(10000000000))).width);
				this->float_width = std::max(GetStringBoundingBox(STR_SHARES_COLUMN_FLOAT).width,
						GetStringBoundingBox(GetString(STR_SHARES_ROW_FLOAT, max_shares, max_shares)).width);
				this->state_width = std::max({GetStringBoundingBox(STR_SHARES_COLUMN_STATE).width,
						GetStringBoundingBox(STR_SHARES_ROW_PUBLIC).width, GetStringBoundingBox(STR_SHARES_ROW_PRIVATE).width});

				uint name_width = 0;
				for (const Company *c : Company::Iterate()) {
					name_width = std::max(name_width, GetStringBoundingBox(GetString(STR_SHARES_HOLDER_COMPANY, c->index, c->index)).width);
				}
				name_width += GetSpriteSize(SPR_COMPANY_ICON).width + gap;

				resize.height = fill.height = GetShareRowHeight();
				size.height = resize.height * 10 + WidgetDimensions::scaled.framerect.Vertical();
				size.width = std::max(size.width, name_width + this->price_width + this->float_width + this->state_width + gap * 3 + WidgetDimensions::scaled.framerect.Horizontal());
				break;
			}
		}
	}

	/** Draw one line of the table. The columns are, from the end: state, shares on the market, price. */
	void DrawColumns(const Rect &r, int y, const std::string &name, const std::string &price, const std::string &shares, const std::string &state, CompanyID icon) const
	{
		const bool rtl = _current_text_dir == TD_RTL;
		const uint gap = WidgetDimensions::scaled.hsep_indent;
		const Dimension icon_size = GetSpriteSize(SPR_COMPANY_ICON);
		const int text_y = y + (GetShareRowHeight() - GetCharacterHeight(FontSize::Normal)) / 2;

		uint offset = 0;
		auto column = [&](uint width, const std::string &text) {
			const Rect cr = r.Indent(offset, !rtl).WithWidth(width, !rtl);
			DrawString(cr.left, cr.right, text_y, text, TextColour::FromString, AlignmentH::End);
			offset += width + gap;
		};
		column(this->state_width, state);
		column(this->float_width, shares);
		column(this->price_width, price);

		const Rect nr = r.Indent(offset, !rtl);
		if (icon != CompanyID::Invalid()) {
			DrawCompanyIcon(icon, nr.WithWidth(icon_size.width, rtl).left, y + (GetShareRowHeight() - icon_size.height) / 2);
		}
		const Rect tr = nr.Indent(icon_size.width + gap, rtl);
		DrawString(tr.left, tr.right, text_y, name);
	}

	/** All companies, in the order they are listed. */
	static std::vector<const Company *> GetCompanies()
	{
		std::vector<const Company *> companies;
		for (const Company *c : Company::Iterate()) companies.push_back(c);
		return companies;
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		const Rect ir = r.Shrink(WidgetDimensions::scaled.framerect);
		switch (widget) {
			case WID_SM_INFO:
				DrawString(ir.left, ir.right, ir.top, GetString(STR_SHARES_MARKET_CASH, _share_state.market_cash));
				DrawString(ir.left, ir.right, ir.top + GetCharacterHeight(FontSize::Normal),
						GetString(STR_SHARES_MARKET_INFLOW, ShareMarketInflow(GetWorldPopulation(), _economy.inflation_prices)));
				break;

			case WID_SM_HEADER:
				this->DrawColumns(ir, ir.top - (GetShareRowHeight() - GetCharacterHeight(FontSize::Normal)) / 2, GetString(STR_SHARES_COLUMN_COMPANY),
						GetString(STR_SHARES_COLUMN_PRICE), GetString(STR_SHARES_COLUMN_FLOAT), GetString(STR_SHARES_COLUMN_STATE), CompanyID::Invalid());
				break;

			case WID_SM_LIST: {
				const std::vector<const Company *> companies = GetCompanies();
				int y = ir.top;
				for (size_t i = this->vscroll->GetPosition(); i < companies.size() && i < static_cast<size_t>(this->vscroll->GetPosition() + this->vscroll->GetCapacity()); i++) {
					const Company *c = companies[i];
					this->DrawColumns(ir, y, GetString(STR_SHARES_HOLDER_COMPANY, c->index, c->index),
							GetString(STR_SHARES_ROW_PRICE, GetSharePrice(c, 100)),
							GetString(STR_SHARES_ROW_FLOAT, c->shares.Get(SHARE_HOLDER_MARKET), c->shares.Issued()),
							GetString(c->shares_public ? STR_SHARES_ROW_PUBLIC : STR_SHARES_ROW_PRIVATE), c->index);
					y += GetShareRowHeight();
				}
				break;
			}
		}
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		switch (widget) {
			case WID_SM_OFFERS:
				ShowShareOffers();
				break;

			case WID_SM_LIST: {
				const auto row = this->vscroll->GetScrolledRowFromWidget(pt.y, this, WID_SM_LIST, WidgetDimensions::scaled.framerect.top);
				const std::vector<const Company *> companies = GetCompanies();
				if (row < 0 || static_cast<size_t>(row) >= companies.size()) break;
				ShowCompanyShares(companies[row]->index);
				break;
			}
		}
	}

	void OnPaint() override
	{
		const SharePropertyDisplayScope property;
		this->vscroll->SetCount(Company::GetNumItems());
		this->DrawWidgets();
	}

	void OnResize() override
	{
		this->vscroll->SetCapacityFromWidget(this, WID_SM_LIST, WidgetDimensions::scaled.framerect.Vertical());
	}

	void OnHundredthTick() override
	{
		this->SetDirty();
	}

	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		if (!gui_scope) return;
		this->vscroll->SetCount(Company::GetNumItems());
		this->SetDirty();
	}
};

static constexpr std::initializer_list<NWidgetPart> _nested_share_market_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Brown),
		NWidget(WWT_CAPTION, Colours::Brown), SetStringTip(STR_SHARES_MARKET_CAPTION, STR_TOOLTIP_WINDOW_TITLE_DRAG_THIS),
		NWidget(WWT_SHADEBOX, Colours::Brown),
		NWidget(WWT_DEFSIZEBOX, Colours::Brown),
		NWidget(WWT_STICKYBOX, Colours::Brown),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Brown, WID_SM_INFO), SetResize(1, 0), EndContainer(),
	NWidget(WWT_PANEL, Colours::Brown, WID_SM_HEADER), SetResize(1, 0), EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Brown, WID_SM_LIST), SetToolTip(STR_SHARES_MARKET_LIST_TOOLTIP), SetScrollbar(WID_SM_SCROLLBAR), SetResize(1, 1), SetFill(1, 1), EndContainer(),
		NWidget(NWID_VSCROLLBAR, Colours::Brown, WID_SM_SCROLLBAR),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PUSHTXTBTN, Colours::Brown, WID_SM_OFFERS), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_OFFERS_BUTTON, STR_SHARES_OFFERS_TOOLTIP),
		NWidget(WWT_RESIZEBOX, Colours::Brown),
	EndContainer(),
};

static WindowDesc _share_market_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "share_market", 0, 0,
	WindowClass::ShareMarket, WindowClass::None,
	{},
	_nested_share_market_widgets
);

/** Show the stock market, if share trading is enabled. */
void ShowShareMarket()
{
	if (!_settings_game.economy.allow_shares) return;

	AllocateWindowDescFront<ShareMarketWindow>(_share_market_desc, 0);
}

/** Window with the open bilateral offers and tender offers. */
struct ShareOffersWindow : public Window {
	ButtonReasons reasons; ///< Why buttons are disabled.
	Scrollbar *vscroll = nullptr;  ///< Scrollbar of the list.
	ShareOfferID selected = 0;     ///< Selected offer or tender offer, their identifiers are distinct. 0 for none.
	ShareOfferID queried = 0;      ///< Tender offer the number of shares was asked for.
	std::function<void()> confirmed_action; ///< Command to send when the player agrees in the confirmation window.

	ShareOffersWindow(WindowDesc &desc, WindowNumber window_number) : Window(desc)
	{
		ResetSharePropertyDisplay();
		this->CreateNestedTree();
		this->vscroll = this->GetScrollbar(WID_SO_SCROLLBAR);
		this->FinishInitNested(window_number);
		this->OnInvalidateData();
	}

	static size_t CountEntries()
	{
		return _share_state.offers.size() + _share_state.tenders.size() + _share_state.money_requests.size();
	}

	/** Height of an entry, which has two lines. */
	static uint GetEntryHeight()
	{
		return GetCharacterHeight(FontSize::Normal) * 2 + WidgetDimensions::scaled.vsep_normal;
	}

	const ShareOffer *GetSelectedOffer() const
	{
		auto it = std::ranges::find(_share_state.offers, this->selected, &ShareOffer::id);
		return it == _share_state.offers.end() ? nullptr : &*it;
	}

	const ShareTender *GetSelectedTender() const
	{
		auto it = std::ranges::find(_share_state.tenders, this->selected, &ShareTender::id);
		return it == _share_state.tenders.end() ? nullptr : &*it;
	}

	const ShareMoneyRequest *GetSelectedRequest() const
	{
		auto it = std::ranges::find(_share_state.money_requests, this->selected, &ShareMoneyRequest::id);
		return it == _share_state.money_requests.end() ? nullptr : &*it;
	}

	static std::string CompanyName(CompanyID company)
	{
		return GetString(STR_SHARES_DROPDOWN_COMPANY, company, company);
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		switch (widget) {
			case WID_SO_LIST:
				resize.height = fill.height = GetEntryHeight();
				size.height = resize.height * 5 + WidgetDimensions::scaled.framerect.Vertical();
				size.width = std::max<uint>(size.width, ScaleGUITrad(520));
				break;

			case WID_SO_DETAIL:
				size.height = GetCharacterHeight(FontSize::Normal) * 2 + WidgetDimensions::scaled.framerect.Vertical();
				break;
		}
	}

	void DrawList(const Rect &r) const
	{
		if (CountEntries() == 0) {
			DrawString(r.left, r.right, r.top, STR_SHARES_OFFERS_NONE);
			return;
		}

		const uint height = GetEntryHeight();
		const size_t first = this->vscroll->GetPosition();
		const size_t end = std::min<size_t>(CountEntries(), first + this->vscroll->GetCapacity());
		int y = r.top;
		for (size_t i = first; i < end; i++) {
			std::string line;
			std::string detail;
			ShareOfferID id;
			if (i < _share_state.offers.size()) {
				const ShareOffer &o = _share_state.offers[i];
				id = o.id;
				line = GetString(STR_SHARES_OFFER_LINE, o.id, CompanyName(o.seller), o.shares, CompanyName(o.target), CompanyName(o.buyer));
				const bool third_party = o.target != o.seller && o.target != o.buyer;
				const StringID str = ShareOfferNeedsApproval(o) ? STR_SHARES_OFFER_DETAIL_WAITING :
						(third_party && o.approved ? STR_SHARES_OFFER_DETAIL_APPROVED : STR_SHARES_OFFER_DETAIL);
				detail = GetString(str, o.price);
			} else if (i >= _share_state.offers.size() + _share_state.tenders.size()) {
				const ShareMoneyRequest &r = _share_state.money_requests[i - _share_state.offers.size() - _share_state.tenders.size()];
				id = r.id;
				line = GetString(STR_SHARES_MONEY_LINE, r.id, CompanyName(r.sender), r.amount, CompanyName(r.dest));
				const Company *sender = Company::GetIfValid(r.sender);
				const uint32_t held = sender == nullptr ? 0 : sender->shares.Issued() - sender->shares.Get(SHARE_HOLDER_MARKET);
				const Money market = GetShareTransferPayment(r.sender, r.dest, r.amount).value_or(0);
				detail = GetString(STR_SHARES_MONEY_DETAIL, GetSharePercent(GetShareMoneyVotes(r), held), 2, market);
			} else {
				const ShareTender &t = _share_state.tenders[i - _share_state.offers.size()];
				id = t.id;
				line = GetString(STR_SHARES_TENDER_LINE, t.id, CompanyName(t.offerer), CompanyName(t.target));
				detail = GetString(t.go_private ? STR_SHARES_TENDER_DETAIL_PRIVATE : STR_SHARES_TENDER_DETAIL, t.price, t.months_left);
			}

			if (id == this->selected) {
				GfxFillRect(Rect{r.left, y, r.right, y + static_cast<int>(height) - 1}, PC_DARK_GREY);
			}
			DrawString(r.left, r.right, y, line);
			DrawString(r.left + WidgetDimensions::scaled.hsep_indent, r.right, y + GetCharacterHeight(FontSize::Normal), detail);
			y += height;
		}
	}

	/** Explain why the selected entry cannot be accepted by the player, if that is so. */
	std::string GetDetailText() const
	{
		if (!Company::IsValidID(_local_company)) return GetString(STR_SHARES_NOTE_SPECTATOR);

		const ShareOffer *offer = this->GetSelectedOffer();
		const ShareTender *tender = this->GetSelectedTender();
		if (offer == nullptr && tender == nullptr && this->GetSelectedRequest() == nullptr) return GetString(STR_SHARES_SELECT_HINT);

		if (offer != nullptr && offer->buyer == _local_company) {
			const CommandCost test = TestShareCommand<Commands::ShareOfferRespond>(offer->id, ShareOfferAction::Accept, Money{INT64_MAX});
			if (test.Failed() && test.GetErrorMessage() != INVALID_STRING_ID) return GetString(STR_SHARES_CANNOT_ACCEPT, test.GetErrorMessage());
		}
		if (tender != nullptr && tender->offerer != _local_company) {
			const CommandCost test = TestShareCommand<Commands::ShareTenderRespond>(tender->id, ShareTenderAction::Accept, uint32_t{1});
			if (test.Failed() && test.GetErrorMessage() != INVALID_STRING_ID) return GetString(STR_SHARES_CANNOT_SELL, test.GetErrorMessage());
		}
		return GetString(STR_SHARES_SELECTED_OK);
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		switch (widget) {
			case WID_SO_LIST:
				this->DrawList(r.Shrink(WidgetDimensions::scaled.framerect));
				break;

			case WID_SO_DETAIL:
				DrawStringMultiLine(r.Shrink(WidgetDimensions::scaled.framerect), this->GetDetailText());
				break;
		}
	}

	/** Enable the buttons whose commands can be used with the selected entry, and remember why the others cannot be. */
	void UpdateButtons()
	{
		StringID accept = STR_SHARES_REASON_SELECT;
		StringID reject = STR_SHARES_REASON_SELECT;
		StringID approve = STR_SHARES_REASON_SELECT;
		StringID tender_accept = STR_SHARES_REASON_SELECT;
		StringID withdraw = STR_SHARES_REASON_SELECT;

		if (!Company::IsValidID(_local_company)) {
			accept = reject = approve = tender_accept = withdraw = STR_SHARES_NOTE_SPECTATOR;
		} else if (const ShareOffer *o = this->GetSelectedOffer(); o != nullptr) {
			auto why = [o](ShareOfferAction action) {
				return GetShareStrictRefusal(Commands::ShareOfferRespond, TestShareCommand<Commands::ShareOfferRespond>(o->id, action, Money{INT64_MAX}));
			};
			accept = why(ShareOfferAction::Accept);
			reject = why(ShareOfferAction::Reject);
			/* The command also takes an approval which changes nothing. */
			approve = ShareOfferNeedsApproval(*o) ? why(ShareOfferAction::Approve) : STR_SHARES_REASON_NO_APPROVAL;
			withdraw = why(ShareOfferAction::Cancel);
			tender_accept = STR_SHARES_REASON_WRONG_KIND;
		} else if (const ShareTender *t = this->GetSelectedTender(); t != nullptr) {
			accept = reject = approve = STR_SHARES_REASON_WRONG_KIND;
			tender_accept = GetShareStrictRefusal(Commands::ShareTenderRespond, TestShareCommand<Commands::ShareTenderRespond>(t->id, ShareTenderAction::Accept, uint32_t{1}));
			withdraw = GetShareStrictRefusal(Commands::ShareTenderRespond, TestShareCommand<Commands::ShareTenderRespond>(t->id, ShareTenderAction::Withdraw, uint32_t{0}));
		} else if (const ShareMoneyRequest *r = this->GetSelectedRequest(); r != nullptr) {
			accept = reject = tender_accept = STR_SHARES_REASON_WRONG_KIND;
			approve = GetShareStrictRefusal(Commands::ShareMoneyApprove, TestShareCommand<Commands::ShareMoneyApprove>(r->id));
			if (r->sender != _local_company) {
				withdraw = STR_SHARES_REASON_SENDER_ONLY;
			} else {
				/* The same command as #PostShareMoneyRequest sends. */
				const Commands cmd = IsShareParentPlayer(GetShareHome(), _local_company) ? Commands::ShareMoneyRequestAsParent : Commands::ShareMoneyRequest;
				withdraw = GetShareStrictRefusal(cmd, TestShareCommand<Commands::ShareMoneyRequest>(r->dest, Money{0}));
			}
		}

		this->reasons.Set(this, WID_SO_ACCEPT, STR_SHARES_ACCEPT_TOOLTIP, accept);
		this->reasons.Set(this, WID_SO_REJECT, STR_SHARES_REJECT_TOOLTIP, reject);
		this->reasons.Set(this, WID_SO_APPROVE, STR_SHARES_APPROVE_TOOLTIP, approve);
		this->reasons.Set(this, WID_SO_TENDER_ACCEPT, STR_SHARES_TENDER_ACCEPT_TOOLTIP, tender_accept);
		this->reasons.Set(this, WID_SO_WITHDRAW, STR_SHARES_WITHDRAW_TOOLTIP, withdraw);
	}

	bool OnTooltip([[maybe_unused]] Point pt, WidgetID widget, TooltipCloseCondition close_cond) override
	{
		return this->reasons.ShowTooltip(this, widget, close_cond);
	}

	void OnPaint() override
	{
		const SharePropertyDisplayScope property;
		this->vscroll->SetCount(std::max<size_t>(CountEntries(), 1));
		this->UpdateButtons();
		this->DrawWidgets();
	}

	void OnResize() override
	{
		this->vscroll->SetCapacityFromWidget(this, WID_SO_LIST, WidgetDimensions::scaled.framerect.Vertical());
	}

	void OnHundredthTick() override
	{
		this->SetDirty();
	}

	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		if (!gui_scope) return;
		if (this->GetSelectedOffer() == nullptr && this->GetSelectedTender() == nullptr && this->GetSelectedRequest() == nullptr) this->selected = 0;
		this->vscroll->SetCount(std::max<size_t>(CountEntries(), 1));
		this->SetDirty();
	}

	/** Ask whether a trade with these figures is wanted. */
	void Confirm(EncodedString &&message, std::function<void()> action)
	{
		/* The number of a company which is removed meanwhile may be in use by another one when the answer comes. The
		 * same question also means something else to another company. */
		this->confirmed_action = [removed = GetShareRemovalCount(), actor = _local_company, action = std::move(action)]() {
			if (removed == GetShareRemovalCount() && actor == _local_company) action();
		};
		ShowQuery(GetEncodedString(STR_SHARES_CONFIRM_CAPTION), std::move(message), this, [](Window *w, bool confirmed) {
			if (confirmed) static_cast<ShareOffersWindow *>(w)->confirmed_action();
		});
	}

	static void Respond(ShareOfferID id, ShareOfferAction action, Money max_total = Money{INT64_MAX})
	{
		Command<Commands::ShareOfferRespond>::Post(STR_ERROR_CAN_T_RESPOND_OFFER, id, action, max_total);
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		switch (widget) {
			case WID_SO_LIST: {
				const auto row = this->vscroll->GetScrolledRowFromWidget(pt.y, this, WID_SO_LIST, WidgetDimensions::scaled.framerect.top);
				if (row < 0 || static_cast<size_t>(row) >= CountEntries()) {
					this->selected = 0;
				} else if (static_cast<size_t>(row) < _share_state.offers.size()) {
					this->selected = _share_state.offers[row].id;
				} else if (static_cast<size_t>(row) < _share_state.offers.size() + _share_state.tenders.size()) {
					this->selected = _share_state.tenders[row - _share_state.offers.size()].id;
				} else {
					this->selected = _share_state.money_requests[row - _share_state.offers.size() - _share_state.tenders.size()].id;
				}
				this->SetDirty();
				break;
			}

			case WID_SO_ACCEPT: {
				const ShareOffer *o = this->GetSelectedOffer();
				if (o == nullptr) break;
				const CommandCost test = TestShareCommand<Commands::ShareOfferRespond>(o->id, ShareOfferAction::Accept, Money{INT64_MAX});
				if (test.Failed()) {
					Respond(o->id, ShareOfferAction::Accept);
					break;
				}
				/* All which is paid, with the part of the market, is shown and is the limit. */
				const Money cost = test.GetCost();
				this->Confirm(GetEncodedString(STR_SHARES_CONFIRM_ACCEPT, cost, o->shares, o->target, o->target),
						[id = o->id, cost]() { Respond(id, ShareOfferAction::Accept, cost); });
				break;
			}

			case WID_SO_REJECT:
				if (this->GetSelectedOffer() != nullptr) Respond(this->selected, ShareOfferAction::Reject);
				break;

			case WID_SO_APPROVE:
				if (this->GetSelectedOffer() != nullptr) {
					Respond(this->selected, ShareOfferAction::Approve);
				} else if (this->GetSelectedRequest() != nullptr) {
					Command<Commands::ShareMoneyApprove>::Post(STR_ERROR_CAN_T_RESPOND_OFFER, this->selected);
				}
				break;

			case WID_SO_WITHDRAW:
				if (this->GetSelectedOffer() != nullptr) {
					Respond(this->selected, ShareOfferAction::Cancel);
				} else if (this->GetSelectedTender() != nullptr) {
					Command<Commands::ShareTenderRespond>::Post(STR_ERROR_CAN_T_RESPOND_OFFER, this->selected, ShareTenderAction::Withdraw, uint32_t{0});
				} else if (const ShareMoneyRequest *r = this->GetSelectedRequest(); r != nullptr) {
					PostShareMoneyRequest(r->dest, 0);
				}
				break;

			case WID_SO_TENDER_ACCEPT: {
				const ShareTender *t = this->GetSelectedTender();
				if (t == nullptr || !Company::IsValidID(t->target)) break;
				const ShareOfferID id = t->id;
				ShowQueryString(fmt::format("{}", Company::Get(t->target)->shares.Get(_local_company)), STR_SHARES_QUERY_TENDER_SELL, 11, this, CS_NUMERAL, QueryStringFlag::AcceptUnchanged);
				this->queried = id;
				break;
			}
		}
	}

	void OnQueryTextFinished(std::optional<std::string> str) override
	{
		const ShareOfferID id = this->queried;
		this->queried = 0;
		if (!str.has_value()) return;

		const auto shares = ParseShareCount(*str);
		auto it = std::ranges::find(_share_state.tenders, id, &ShareTender::id);
		if (!shares.has_value() || *shares == 0 || it == _share_state.tenders.end()) return;

		auto post = [id, n = *shares]() {
			Command<Commands::ShareTenderRespond>::Post(STR_ERROR_CAN_T_RESPOND_OFFER, id, ShareTenderAction::Accept, n);
		};
		/* Sending a command which fails only shows why it does. */
		const CommandCost test = TestShareCommand<Commands::ShareTenderRespond>(id, ShareTenderAction::Accept, *shares);
		if (test.Failed()) {
			post();
			return;
		}
		/* A low price may cost the seller a payment to the market, which is taken from what it receives. */
		this->Confirm(GetEncodedString(STR_SHARES_CONFIRM_TENDER_SELL, *shares, it->target, it->target, -test.GetCost()), post);
	}
};

static constexpr std::initializer_list<NWidgetPart> _nested_share_offers_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Brown),
		NWidget(WWT_CAPTION, Colours::Brown), SetStringTip(STR_SHARES_OFFERS_CAPTION, STR_TOOLTIP_WINDOW_TITLE_DRAG_THIS),
		NWidget(WWT_SHADEBOX, Colours::Brown),
		NWidget(WWT_DEFSIZEBOX, Colours::Brown),
		NWidget(WWT_STICKYBOX, Colours::Brown),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Brown, WID_SO_LIST), SetToolTip(STR_SHARES_OFFERS_LIST_TOOLTIP), SetScrollbar(WID_SO_SCROLLBAR), SetResize(1, 1), SetFill(1, 1), EndContainer(),
		NWidget(NWID_VSCROLLBAR, Colours::Brown, WID_SO_SCROLLBAR),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Brown, WID_SO_DETAIL), SetResize(1, 0), EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
			NWidget(WWT_PUSHTXTBTN, Colours::Brown, WID_SO_ACCEPT), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_ACCEPT_BUTTON, STR_SHARES_ACCEPT_TOOLTIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Brown, WID_SO_REJECT), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_REJECT_BUTTON, STR_SHARES_REJECT_TOOLTIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Brown, WID_SO_APPROVE), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_APPROVE_BUTTON, STR_SHARES_APPROVE_TOOLTIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Brown, WID_SO_TENDER_ACCEPT), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_TENDER_ACCEPT_BUTTON, STR_SHARES_TENDER_ACCEPT_TOOLTIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Brown, WID_SO_WITHDRAW), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_SHARES_WITHDRAW_BUTTON, STR_SHARES_WITHDRAW_TOOLTIP),
		EndContainer(),
		NWidget(WWT_RESIZEBOX, Colours::Brown),
	EndContainer(),
};

static WindowDesc _share_offers_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "share_offers", 0, 0,
	WindowClass::ShareOffers, WindowClass::None,
	{},
	_nested_share_offers_widgets
);

/** Show the open offers, if share trading is enabled. */
void ShowShareOffers()
{
	if (!_settings_game.economy.allow_shares) return;

	AllocateWindowDescFront<ShareOffersWindow>(_share_offers_desc, 0);
}

/**
 * Tell the player about a new bilateral offer which is for them, either as buyer or as issuing company whose approval
 * is needed. News are local to each player and not part of the game state.
 * @param offer The new offer.
 */
void AddShareOfferNews(const ShareOffer &offer)
{
	EncodedString headline;
	if (offer.buyer == _local_company) {
		headline = GetEncodedString(STR_NEWS_SHARE_OFFER, offer.seller, offer.shares, offer.target, offer.price);
	} else if (offer.target == _local_company && ShareOfferNeedsApproval(offer)) {
		headline = GetEncodedString(STR_NEWS_SHARE_APPROVAL, offer.seller, offer.shares, offer.buyer);
	} else {
		return;
	}
	AddNewsItem(std::move(headline), NewsType::CompanyInfo, NewsStyle::Normal, NewsFlag::ShareOffers);
}

/**
 * Tell the player about a new tender offer for their company or for shares they hold.
 * @param tender The new tender offer.
 */
void AddShareTenderNews(const ShareTender &tender)
{
	const Company *target = Company::GetIfValid(tender.target);
	if (target == nullptr || !Company::IsValidID(_local_company) || tender.offerer == _local_company) return;
	if (tender.target != _local_company && target->shares.Get(_local_company) == 0) return;

	AddNewsItem(GetEncodedString(STR_NEWS_SHARE_TENDER, tender.offerer, tender.target, tender.price),
			NewsType::CompanyInfo, NewsStyle::Normal, NewsFlag::ShareOffers);
}

/**
 * Tell the player that their parent company allows their company to issue new shares.
 * @param target The subsidiary.
 * @param shares Number of shares it may issue.
 */
void AddShareIssueApprovalNews(CompanyID target, uint32_t shares)
{
	const CompanyID parent = GetParentCompany(target);
	if (target != _local_company || shares == 0 || parent == CompanyID::Invalid()) return;
	AddNewsItem(GetEncodedString(STR_NEWS_SHARE_ISSUE_APPROVAL, parent, shares), NewsType::CompanyInfo, NewsStyle::Normal, {});
}

/**
 * Tell the player that a company they hold shares of asks them to agree to a money transfer.
 * @param request The new request.
 */
void AddShareMoneyRequestNews(const ShareMoneyRequest &request)
{
	const Company *sender = Company::GetIfValid(request.sender);
	if (sender == nullptr || !Company::IsValidID(_local_company) || request.sender == _local_company) return;
	if (sender->shares.Get(_local_company) == 0 || std::ranges::find(request.approved, _local_company) != request.approved.end()) return;
	AddNewsItem(GetEncodedString(STR_NEWS_SHARE_MONEY_REQUEST, request.sender, request.amount, request.dest),
			NewsType::CompanyInfo, NewsStyle::Normal, NewsFlag::ShareOffers);
}

/**
 * Tell the player that money went from or to their company with the agreement of the shareholders.
 * @param request The request which has been carried out.
 */
void AddShareMoneySentNews(const ShareMoneyRequest &request)
{
	if (_local_company != request.sender && _local_company != request.dest) return;
	AddNewsItem(GetEncodedString(STR_NEWS_SHARE_MONEY_SENT, request.sender, request.amount, request.dest),
			NewsType::CompanyInfo, NewsStyle::Normal, {});
}

/**
 * Tell everybody that a company takes over part of the debt of a bankrupt one.
 * @param bankrupt The bankrupt company, which is about to be removed.
 * @param receiver The company which takes it over.
 * @param amount The loan it gets.
 */
void AddDebtPursuedNews(const Company *bankrupt, CompanyID receiver, Money amount)
{
	/* The name is stored as text, as the company will be gone. */
	const std::string name = bankrupt->name.empty() ? GetString(STR_COMPANY_NAME, bankrupt->index) : bankrupt->name;
	AddNewsItem(GetEncodedString(STR_NEWS_ASSET_DEBT_PURSUED, receiver, amount, name),
			NewsType::CompanyInfo, NewsStyle::Normal, {});
}

/** Refresh the share windows after the share data has changed. */
void InvalidateShareWindows()
{
	InvalidateWindowClassesData(WindowClass::CompanyShares);
	InvalidateWindowClassesData(WindowClass::ShareMarket);
	InvalidateWindowClassesData(WindowClass::ShareOffers);
	InvalidateWindowClassesData(WindowClass::AssetTransfer);
}

/** Close all share windows, when share trading is switched off. */
void CloseShareWindows()
{
	CloseWindowByClass(WindowClass::CompanyShares);
	CloseWindowByClass(WindowClass::ShareMarket);
	CloseWindowByClass(WindowClass::ShareOffers);
	CloseWindowByClass(WindowClass::AssetTransfer);
}
