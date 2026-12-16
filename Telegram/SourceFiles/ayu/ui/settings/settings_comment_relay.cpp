#include "ayu/ui/settings/settings_comment_relay.h"

#include "ayu/features/comment_relay/comment_relay.h"
#include "ayu/ui/settings/settings_main.h"
#include "boxes/abstract_box.h"
#include "core/application.h"
#include "data/data_user.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "settings/settings_builder.h"
#include "settings/settings_common.h"
#include "styles/style_menu_icons.h"
#include "styles/style_settings.h"
#include "ui/boxes/confirm_box.h"
#include "ui/boxes/single_choice_box.h"
#include "ui/widgets/checkbox.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_session_controller.h"

namespace Settings {

using namespace Builder;

namespace {

struct AccountChoice {
	uint64 userId = 0;
	QString label;
};

std::vector<AccountChoice> ListAccountChoices() {
	std::vector<AccountChoice> out;
	out.push_back({ 0, u"未选择（禁用）"_q });
	for (const auto &[index, account] : Core::App().domain().accounts()) {
		if (const auto session = account->maybeSession()) {
			const auto self = session->user();
			const auto uid = session->userId().bare;
			const auto name = self->name();
			const auto uname = self->username();
			const auto label = uname.isEmpty()
				? u"%1 (ID:%2)"_q.arg(name).arg(uid)
				: u"%1 (@%2)"_q.arg(name, uname);
			out.push_back({ uid, label });
		}
	}
	return out;
}

QString AccountLabelFor(uint64 userId) {
	if (!userId) {
		return u"未选择"_q;
	}
	for (const auto &c : ListAccountChoices()) {
		if (c.userId == userId) {
			return c.label;
		}
	}
	return u"ID:%1 (未登录)"_q.arg(userId);
}

void BuildAccountPicker(
		SectionBuilder &builder,
		const QString &id,
		const QString &title,
		bool isMain) {
	auto currentLabel = rpl::single(rpl::empty)
		| rpl::then(CommentRelay::ConfigUpdates())
		| rpl::map([=] {
			const auto cfg = CommentRelay::GetConfig();
			return AccountLabelFor(isMain ? cfg.mainUserId : cfg.altUserId);
		});

	const auto controller = builder.controller();
	builder.addButton({
		.id = id,
		.title = rpl::single(title),
		.label = std::move(currentLabel),
		.onClick = [=] {
			const auto choices = ListAccountChoices();
			std::vector<QString> labels;
			labels.reserve(choices.size());
			const auto cfg = CommentRelay::GetConfig();
			const auto cur = isMain ? cfg.mainUserId : cfg.altUserId;
			int initial = 0;
			for (int i = 0; i < int(choices.size()); ++i) {
				labels.push_back(choices[i].label);
				if (choices[i].userId == cur) {
					initial = i;
				}
			}
			controller->show(Box([=](not_null<Ui::GenericBox*> box) {
				SingleChoiceBox(box, {
					.title = rpl::single(title),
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

void BuildContent(SectionBuilder &builder) {
	builder.addSkip();
	builder.addSubsectionTitle(rpl::single(u"账号锁定（按数字 user_id）"_q));
	BuildAccountPicker(builder, u"ayu/relay_main"_q, u"大号（被限制账号）"_q, true);
	BuildAccountPicker(builder, u"ayu/relay_alt"_q, u"代发小号"_q, false);

	builder.addSkip();
	builder.addDivider();
	builder.addSkip();

	builder.addSubsectionTitle(rpl::single(u"中转开关"_q));
	if (const auto cb = builder.addCheckbox({
		.id = u"ayu/relay_enabled"_q,
		.title = rpl::single(u"启用评论区代发"_q),
		.checked = CommentRelay::GetConfig().enabled,
	})) {
		cb->checkedChanges() | rpl::on_next([](bool v) {
			auto cfg = CommentRelay::GetConfig();
			cfg.enabled = v;
			CommentRelay::SetConfig(cfg);
		}, cb->lifetime());
	}
	if (const auto cb = builder.addCheckbox({
		.id = u"ayu/relay_auto_comments"_q,
		.title = rpl::single(u"自动覆盖任意公开频道评论区（免入群）"_q),
		.checked = CommentRelay::GetConfig().autoComments,
	})) {
		cb->checkedChanges() | rpl::on_next([](bool v) {
			auto cfg = CommentRelay::GetConfig();
			cfg.autoComments = v;
			CommentRelay::SetConfig(cfg);
		}, cb->lifetime());
	}
	if (const auto cb = builder.addCheckbox({
		.id = u"ayu/relay_skip_admin"_q,
		.title = rpl::single(u"群主 / 管理员群自动避让"_q),
		.checked = CommentRelay::GetConfig().skipAdminGroups,
	})) {
		cb->checkedChanges() | rpl::on_next([](bool v) {
			auto cfg = CommentRelay::GetConfig();
			cfg.skipAdminGroups = v;
			CommentRelay::SetConfig(cfg);
		}, cb->lifetime());
	}

	builder.addSkip();
	builder.addDivider();
	builder.addSkip();

	builder.addSubsectionTitle(rpl::single(u"状态与日志"_q));
	const auto controller = builder.controller();
	builder.addButton({
		.id = u"ayu/relay_logs"_q,
		.title = rpl::single(u"查看最近简化日志"_q),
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
	return rpl::single(u"Comment Relay"_q);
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
