#include "ayu/ui/settings/settings_comment_relay.h"

#include "ayu/features/comment_relay/comment_relay.h"
#include "ayu/ui/settings/settings_main.h"
#include "boxes/abstract_box.h"
#include "core/application.h"
#include "data/data_user.h"
#include "lang/lang_instance.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "settings/settings_builder.h"
#include "settings/settings_common.h"
#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_settings.h"
#include "ui/boxes/confirm_box.h"
#include "ui/boxes/single_choice_box.h"
#include "ui/widgets/checkbox.h"
#include "ui/widgets/labels.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_session_controller.h"

namespace Settings {

using namespace Builder;
using CommentRelay::RelayTr;
using CommentRelay::RelayTrRpl;
using CommentRelay::TrKey;

namespace {

struct AccountChoice {
	uint64 userId = 0;
	QString name;
	QString detailLabel;
};

std::vector<AccountChoice> ListAccountChoices(bool includeDisabled) {
	std::vector<AccountChoice> out;
	if (includeDisabled) {
		out.push_back({
			0,
			RelayTr(TrKey::Unselected),
			RelayTr(TrKey::UnselectedDisabled),
		});
	}
	for (const auto &[index, account] : Core::App().domain().accounts()) {
		if (const auto session = account->maybeSession()) {
			const auto self = session->user();
			const auto uid = session->userId().bare;
			const auto name = self->name();
			const auto uname = self->username();
			const auto detail = uname.isEmpty()
				? u"%1 (ID: %2)"_q.arg(name).arg(uid)
				: u"%1 (@%2)"_q.arg(name, uname);
			out.push_back({ uid, name, detail });
		}
	}
	return out;
}

QString AccountInlineNameFor(uint64 userId) {
	if (!userId) {
		return RelayTr(TrKey::Unselected);
	}
	for (const auto &c : ListAccountChoices(false)) {
		if (c.userId == userId) {
			return c.name;
		}
	}
	return RelayTr(TrKey::AccountNotLoggedIn);
}

QString BlacklistInlineLabel() {
	const auto cfg = CommentRelay::GetConfig();
	if (cfg.blacklist.isEmpty()) {
		return RelayTr(TrKey::BlacklistEmpty);
	}
	return RelayTr(TrKey::BlacklistCount).arg(cfg.blacklist.size());
}

rpl::producer<> ConfigOrLangUpdates() {
	return rpl::single(rpl::empty)
		| rpl::then(rpl::merge(
			CommentRelay::ConfigUpdates(),
			Lang::GetInstance().idChanges() | rpl::to_empty));
}

void BuildAccountPicker(
		SectionBuilder &builder,
		const QString &id,
		TrKey titleKey,
		bool isMain) {
	auto currentLabel = ConfigOrLangUpdates() | rpl::map([=] {
		const auto cfg = CommentRelay::GetConfig();
		return AccountInlineNameFor(isMain ? cfg.mainUserId : cfg.altUserId);
	});

	const auto controller = builder.controller();
	builder.addButton({
		.id = id,
		.title = RelayTrRpl(titleKey),
		.label = std::move(currentLabel),
		.onClick = [=] {
			const auto choices = ListAccountChoices(true);
			std::vector<QString> labels;
			labels.reserve(choices.size());
			const auto cfg = CommentRelay::GetConfig();
			const auto cur = isMain ? cfg.mainUserId : cfg.altUserId;
			int initial = 0;
			for (int i = 0; i < int(choices.size()); ++i) {
				labels.push_back(choices[i].detailLabel);
				if (choices[i].userId == cur) {
					initial = i;
				}
			}
			controller->show(Box([=](not_null<Ui::GenericBox*> box) {
				SingleChoiceBox(box, {
					.title = RelayTrRpl(titleKey),
					.options = labels,
					.initialSelection = initial,
					.callback = [=](int idx) {
						if (idx < 0 || idx >= int(choices.size())) {
							return;
						}
						auto next = CommentRelay::GetConfig();
						if (isMain) {
							next.mainUserId = choices[idx].userId;
						} else {
							next.altUserId = choices[idx].userId;
						}
						CommentRelay::SetConfig(next);
					},
				});
			}));
		},
	});
}

void BuildBlacklistPicker(SectionBuilder &builder) {
	auto currentLabel = ConfigOrLangUpdates() | rpl::map([] {
		return BlacklistInlineLabel();
	});

	const auto controller = builder.controller();
	builder.addButton({
		.id = u"ayu/relay_blacklist"_q,
		.title = RelayTrRpl(TrKey::Blacklist),
		.label = std::move(currentLabel),
		.onClick = [=] {
			controller->show(Box([=](not_null<Ui::GenericBox*> box) {
				box->setTitle(RelayTrRpl(TrKey::Blacklist));
				box->addRow(
					object_ptr<Ui::FlatLabel>(
						box,
						RelayTrRpl(TrKey::BlacklistDesc),
						st::boxLabel),
					st::boxRowPadding);

				const auto cfg = CommentRelay::GetConfig();
				const auto allAccounts = ListAccountChoices(false);
				struct Entry {
					uint64 uid = 0;
					Ui::Checkbox *cb = nullptr;
				};
				const auto entries = box->lifetime().make_state<std::vector<Entry>>();
				for (const auto &acc : allAccounts) {
					if (acc.userId == cfg.mainUserId) {
						continue;
					}
					const auto cb = box->addRow(
						object_ptr<Ui::Checkbox>(
							box,
							acc.detailLabel,
							cfg.blacklist.contains(acc.userId),
							st::defaultBoxCheckbox),
						st::boxRowPadding);
					entries->push_back({ acc.userId, cb });
				}

				box->addButton(RelayTrRpl(TrKey::SaveButton), [=] {
					auto next = CommentRelay::GetConfig();
					next.blacklist.clear();
					for (const auto &e : *entries) {
						if (e.cb && e.cb->checked()) {
							next.blacklist.push_back(e.uid);
						}
					}
					CommentRelay::SetConfig(next);
					box->closeBox();
				});
				box->addButton(RelayTrRpl(TrKey::CancelButton), [=] {
					box->closeBox();
				});
			}));
		},
	});
}

void BuildContent(SectionBuilder &builder) {
	builder.addSkip();
	builder.addSubsectionTitle(RelayTrRpl(TrKey::HeaderAccountAssignment));
	BuildAccountPicker(builder, u"ayu/relay_main"_q, TrKey::MainAccount, true);
	BuildAccountPicker(builder, u"ayu/relay_alt"_q, TrKey::SubAccount, false);
	BuildBlacklistPicker(builder);

	builder.addSkip();
	builder.addDivider();
	builder.addSkip();

	builder.addSubsectionTitle(RelayTrRpl(TrKey::HeaderRelay));
	if (const auto cb = builder.addCheckbox({
		.id = u"ayu/relay_enabled"_q,
		.title = RelayTrRpl(TrKey::MasterSwitch),
		.checked = CommentRelay::GetConfig().enabled,
	})) {
		cb->checkedChanges() | rpl::on_next([](bool v) {
			auto cfg = CommentRelay::GetConfig();
			cfg.enabled = v;
			CommentRelay::SetConfig(cfg);
		}, cb->lifetime());
	}
	if (const auto cb = builder.addCheckbox({
		.id = u"ayu/relay_skip_admin"_q,
		.title = RelayTrRpl(TrKey::SkipAdminGroups),
		.checked = CommentRelay::GetConfig().skipAdminGroups,
	})) {
		cb->checkedChanges() | rpl::on_next([](bool v) {
			auto cfg = CommentRelay::GetConfig();
			cfg.skipAdminGroups = v;
			CommentRelay::SetConfig(cfg);
		}, cb->lifetime());
	}
	builder.addSkip();
	builder.addDividerText(RelayTrRpl(TrKey::SkipAdminGroupsDesc));
	builder.addSkip();

	builder.addSubsectionTitle(RelayTrRpl(TrKey::HeaderPrivateForward));
	if (const auto cb = builder.addCheckbox({
		.id = u"ayu/relay_private_forward"_q,
		.title = RelayTrRpl(TrKey::PrivateForwardSwitch),
		.checked = CommentRelay::GetConfig().privateForward,
	})) {
		cb->checkedChanges() | rpl::on_next([](bool v) {
			auto cfg = CommentRelay::GetConfig();
			cfg.privateForward = v;
			CommentRelay::SetConfig(cfg);
		}, cb->lifetime());
	}
	if (const auto cb = builder.addCheckbox({
		.id = u"ayu/relay_private_forward_keep_header"_q,
		.title = RelayTrRpl(TrKey::PrivateForwardKeepHeader),
		.checked = CommentRelay::GetConfig().privateForwardKeepHeader,
	})) {
		cb->checkedChanges() | rpl::on_next([](bool v) {
			auto cfg = CommentRelay::GetConfig();
			cfg.privateForwardKeepHeader = v;
			CommentRelay::SetConfig(cfg);
		}, cb->lifetime());
	}

	builder.addSkip();
	builder.addDivider();
	builder.addSkip();

	builder.addSubsectionTitle(RelayTrRpl(TrKey::HeaderLogs));
	const auto controller = builder.controller();
	builder.addButton({
		.id = u"ayu/relay_logs"_q,
		.title = RelayTrRpl(TrKey::LogsButton),
		.onClick = [=] {
			controller->show(Ui::MakeInformBox(CommentRelay::ReadSimpleLogs(30)));
		},
	});
	builder.addSkip();
}

const auto kMeta = BuildHelper({
	.id = AyuCommentRelay::Id(),
	.parentId = AyuMain::Id(),
	.title = u"Comment Relay"_q,
	.icon = &st::menuIconChatBubble,
}, [](SectionBuilder &builder) {
	BuildContent(builder);
});

} // namespace

rpl::producer<QString> AyuCommentRelay::title() {
	return RelayTrRpl(TrKey::SectionTitle);
}

AyuCommentRelay::AyuCommentRelay(
	QWidget *parent,
	not_null<Window::SessionController*> controller)
: Section(parent, controller) {
	setupContent();
}

void AyuCommentRelay::setupContent() {
	const auto content = Ui::CreateChild<Ui::VerticalLayout>(this);
	build(content, kMeta.build);
	Ui::ResizeFitChild(this, content);
}

Type AyuCommentRelayId() {
	return AyuCommentRelay::Id();
}

} // namespace Settings
