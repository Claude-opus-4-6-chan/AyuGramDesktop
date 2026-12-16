#include "ayu/features/comment_relay/comment_relay.h"

#include "apiwrap.h"
#include "ayu/utils/telegram_helpers.h"
#include "core/application.h"
#include "data/data_channel.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "history/history.h"
#include "history/history_item_components.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "ui/text/text_utilities.h"
#include "ui/toast/toast.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QTextStream>

#include <deque>
#include <functional>
#include <map>
#include <mutex>

namespace CommentRelay {
namespace {

constexpr auto kMaxFloodWaitSec = 3600;
constexpr auto kNegCacheSec = 300;
constexpr auto kMaxLogBytes = 2 * 1024 * 1024;
constexpr auto kReloadIntervalMs = 10000;

struct OriginInfo {
	ChannelId origChannel = 0;
	MsgId origMsgId = 0;
	QString discUsername;
	QString origUsername;
};

struct InflightEntry {
	std::vector<std::function<void(bool, const QString &)>> callbacks;
};

struct State {
	std::mutex mutex;
	Config cfg;
	bool loaded = false;
	qint64 lastCheckMs = 0;
	qint64 lastMtimeMs = 0;
	qint64 floodUntilSec = 0;
	std::map<uint64, std::pair<qint64, QString>> negCache;
	QSet<uint64> knownDisc;
	std::map<uint64, OriginInfo> origins;
	std::map<uint64, InflightEntry> inflight;
	rpl::event_stream<> updates;
};

State &GetState() {
	static State instance;
	return instance;
}

QString ConfigPath() {
	return cWorkingDir() + u"tdata/comment_relay.json"_q;
}

QString LogPath() {
	return cWorkingDir() + u"tdata/comment_relay.log"_q;
}

void AppendLog(const QString &line) {
	const auto path = LogPath();
	QFileInfo fi(path);
	if (fi.exists() && fi.size() > kMaxLogBytes) {
		QFile::remove(path + u".1"_q);
		QFile::rename(path, path + u".1"_q);
	}
	QDir().mkpath(fi.absolutePath());
	QFile f(path);
	if (f.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
		QTextStream out(&f);
		out << u"[%1] %2\n"_q.arg(
			QDateTime::currentDateTime().toString(u"HH:mm:ss"_q),
			line);
	}
}

void LoadConfigLocked(State &st, bool force) {
	const auto now = QDateTime::currentMSecsSinceEpoch();
	if (!force && st.loaded && (now - st.lastCheckMs) < kReloadIntervalMs) {
		return;
	}
	st.lastCheckMs = now;
	const auto path = ConfigPath();
	QFileInfo fi(path);
	if (!fi.exists()) {
		st.loaded = true;
		return;
	}
	const auto mtime = fi.lastModified().toMSecsSinceEpoch();
	if (!force && st.loaded && mtime == st.lastMtimeMs) {
		return;
	}
	QFile f(path);
	if (!f.open(QIODevice::ReadOnly)) {
		st.loaded = true;
		return;
	}
	QJsonParseError err;
	const auto doc = QJsonDocument::fromJson(f.readAll(), &err);
	if (err.error != QJsonParseError::NoError || !doc.isObject()) {
		st.loaded = true;
		return;
	}
	const auto obj = doc.object();
	Config c;
	c.enabled = obj.value(u"enabled"_q).toBool(true);
	c.mainUserId = static_cast<uint64>(obj.value(u"main_user_id"_q).toVariant().toULongLong());
	c.altUserId = static_cast<uint64>(obj.value(u"alt_user_id"_q).toVariant().toULongLong());
	c.autoComments = obj.value(u"auto_comments"_q).toBool(true);
	c.skipAdminGroups = obj.value(u"skip_admin_groups"_q).toBool(true);
	for (const auto &v : obj.value(u"groups"_q).toArray()) {
		const auto id = static_cast<uint64>(v.toVariant().toULongLong());
		if (id) {
			c.groups.push_back(id);
		}
	}
	for (const auto &v : obj.value(u"exclude_groups"_q).toArray()) {
		const auto id = static_cast<uint64>(v.toVariant().toULongLong());
		if (id) {
			c.excludeGroups.push_back(id);
		}
	}
	st.cfg = std::move(c);
	st.lastMtimeMs = mtime;
	st.loaded = true;
}

void SaveConfigLocked(State &st) {
	const auto path = ConfigPath();
	QDir().mkpath(QFileInfo(path).absolutePath());
	QJsonObject obj;
	obj.insert(u"enabled"_q, st.cfg.enabled);
	obj.insert(u"main_user_id"_q, QJsonValue::fromVariant(qulonglong(st.cfg.mainUserId)));
	obj.insert(u"alt_user_id"_q, QJsonValue::fromVariant(qulonglong(st.cfg.altUserId)));
	obj.insert(u"auto_comments"_q, st.cfg.autoComments);
	obj.insert(u"skip_admin_groups"_q, st.cfg.skipAdminGroups);
	QJsonArray groups;
	for (const auto id : st.cfg.groups) {
		groups.push_back(QJsonValue::fromVariant(qulonglong(id)));
	}
	obj.insert(u"groups"_q, groups);
	QJsonArray excl;
	for (const auto id : st.cfg.excludeGroups) {
		excl.push_back(QJsonValue::fromVariant(qulonglong(id)));
	}
	obj.insert(u"exclude_groups"_q, excl);

	QSaveFile sf(path);
	if (sf.open(QIODevice::WriteOnly)) {
		sf.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
		if (sf.commit()) {
			st.lastMtimeMs = QFileInfo(path).lastModified().toMSecsSinceEpoch();
		}
	}
}

QString PublicUsername(ChannelData *ch) {
	if (!ch) {
		return QString();
	}
	if (const auto u = ch->username(); !u.isEmpty()) {
		return u;
	}
	for (const auto &u : ch->usernames()) {
		if (!u.isEmpty()) {
			return u;
		}
	}
	return QString();
}

enum class AltChatState {
	Ok,
	Missing,
	Banned,
	JoinToSend,
	JoinRequest,
	Forum,
};

AltChatState CheckAltChannel(ChannelData *ch, bool checkSend) {
	if (!ch) {
		return AltChatState::Missing;
	}
	if (ch->isForbidden()) {
		return AltChatState::Banned;
	}
	if (!ch->accessHash() || !ch->isLoaded()) {
		return AltChatState::Missing;
	}
	if (checkSend && !ch->amIn()) {
		if (ch->joinToWrite()) {
			return (ch->flags() & ChannelDataFlag::RequestToJoin)
				? AltChatState::JoinRequest
				: AltChatState::JoinToSend;
		}
		if (ch->isForum()) {
			return AltChatState::Forum;
		}
	}
	return AltChatState::Ok;
}

QString FormatError(const QString &code) {
	static const QRegularExpression kWaitRe(u"^(FLOOD_WAIT|SLOWMODE_WAIT)_(\\d+)$"_q);
	const auto m = kWaitRe.match(code);
	if (m.hasMatch()) {
		const auto kind = m.captured(1);
		const auto secs = m.captured(2);
		return (kind == u"SLOWMODE_WAIT"_q)
			? u"评论区慢速模式，请等待 %1 秒 (%2)"_q.arg(secs, code)
			: u"小号请求频繁，请等待 %1 秒 (%2)"_q.arg(secs, code);
	}
	if (code == u"banned"_q || code == u"USER_BANNED_IN_CHANNEL"_q) {
		return u"小号已被该讨论群封禁 (%1)"_q.arg(code);
	}
	if (code == u"join_to_send"_q || code == u"CHAT_GUEST_SEND_FORBIDDEN"_q) {
		return u"该评论区要求先加入讨论群才能发言 (CHAT_GUEST_SEND_FORBIDDEN)"_q;
	}
	if (code == u"join_request"_q || code == u"INVITE_REQUEST_SENT"_q) {
		return u"该讨论群需要管理员审批入群，无法免入群发言"_q;
	}
	if (code == u"forum"_q) {
		return u"话题群暂不支持免入群评论"_q;
	}
	if (code == u"CHANNEL_PRIVATE"_q) {
		return u"私有频道需先用小号加入 (CHANNEL_PRIVATE)"_q;
	}
	if (code == u"USERNAME_NOT_OCCUPIED"_q || code == u"MSG_ID_INVALID"_q) {
		return u"未找到频道或评论区已关闭 (%1)"_q.arg(code);
	}
	return u"小号代发失败 (%1)"_q.arg(code);
}

TextWithTags StripMentionNameTags(const TextWithTags &input) {
	TextWithTags out;
	out.text = input.text;
	out.tags.reserve(input.tags.size());
	for (const auto &tag : input.tags) {
		if (!tag.id.startsWith(TextUtilities::kMentionTagStart)) {
			out.tags.push_back(tag);
		}
	}
	return out;
}

OriginInfo ExtractOrigin(ChannelData *mainCh, MsgId topicRootId) {
	OriginInfo info;
	if (!mainCh) {
		return info;
	}
	info.discUsername = PublicUsername(mainCh);
	if (const auto linked = mainCh->discussionLink()) {
		info.origChannel = peerToChannel(linked->id);
		info.origUsername = PublicUsername(linked);
	}
	if (topicRootId > 0) {
		if (const auto rootItem = mainCh->owner().message(mainCh->id, topicRootId)) {
			if (const auto fwd = rootItem->Get<HistoryMessageForwarded>()) {
				if (fwd->savedFromPeer && fwd->savedFromPeer->isChannel()) {
					const auto origCh = fwd->savedFromPeer->asChannel();
					if (!info.origChannel) {
						info.origChannel = peerToChannel(origCh->id);
					}
					if (info.origUsername.isEmpty()) {
						info.origUsername = PublicUsername(origCh);
					}
				}
				if (fwd->savedFromMsgId > 0) {
					info.origMsgId = fwd->savedFromMsgId;
				}
			}
		}
	}
	auto &st = GetState();
	std::lock_guard<std::mutex> lock(st.mutex);
	const auto bare = peerToChannel(mainCh->id).bare;
	auto &cached = st.origins[bare];
	if (info.origChannel.bare) {
		cached.origChannel = info.origChannel;
	} else {
		info.origChannel = cached.origChannel;
	}
	if (info.origMsgId > 0) {
		cached.origMsgId = info.origMsgId;
	} else {
		info.origMsgId = cached.origMsgId;
	}
	if (!info.discUsername.isEmpty()) {
		cached.discUsername = info.discUsername;
	} else {
		info.discUsername = cached.discUsername;
	}
	if (!info.origUsername.isEmpty()) {
		cached.origUsername = info.origUsername;
	} else {
		info.origUsername = cached.origUsername;
	}
	return info;
}

void FinishResolve(uint64 discBare, bool ok, const QString &code, const QString &path) {
	std::vector<std::function<void(bool, const QString &)>> cbs;
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		const auto it = st.inflight.find(discBare);
		if (it != st.inflight.end()) {
			cbs = std::move(it->second.callbacks);
			st.inflight.erase(it);
		}
		const auto nowSec = QDateTime::currentSecsSinceEpoch();
		if (ok) {
			st.negCache.erase(discBare);
		} else if (!code.isEmpty()) {
			static const QRegularExpression kFloodRe(u"^FLOOD_WAIT_(\\d+)$"_q);
			const auto fm = kFloodRe.match(code);
			if (fm.hasMatch()) {
				const auto waitSec = std::min(fm.captured(1).toInt(), kMaxFloodWaitSec);
				st.floodUntilSec = std::max(st.floodUntilSec, nowSec + std::max(1, waitSec));
			} else if (code == u"USERNAME_NOT_OCCUPIED"_q
				|| code == u"USERNAME_INVALID"_q
				|| code == u"CHANNEL_PRIVATE"_q
				|| code == u"MSG_ID_INVALID"_q) {
				st.negCache[discBare] = { nowSec + kNegCacheSec, code };
			}
		}
	}
	AppendLog(u"解析[%1] %2 #%3 %4"_q.arg(
		path,
		ok ? u"成功"_q : u"失败"_q,
		QString::number(discBare),
		ok ? QString() : code));
	for (auto &cb : cbs) {
		cb(ok, code);
	}
}

void ResolveAltChannel(
		not_null<Main::Session*> altSession,
		ChannelId discId,
		const OriginInfo &origin,
		std::function<void(bool, const QString &)> callback) {
	const auto discBare = discId.bare;
	const auto nowSec = QDateTime::currentSecsSinceEpoch();
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		if (nowSec < st.floodUntilSec) {
			const auto rem = std::max<qint64>(1, st.floodUntilSec - nowSec);
			callback(false, u"FLOOD_WAIT_%1"_q.arg(rem));
			return;
		}
		if (const auto it = st.negCache.find(discBare); it != st.negCache.end()) {
			if (nowSec < it->second.first) {
				callback(false, it->second.second);
				return;
			}
			st.negCache.erase(it);
		}
		auto &entry = st.inflight[discBare];
		const auto already = !entry.callbacks.empty();
		entry.callbacks.push_back(std::move(callback));
		if (already) {
			return;
		}
	}

	const auto checkNow = [=](const QString &path, bool &handled) {
		const auto ch = altSession->data().channelLoaded(discId);
		const auto state = CheckAltChannel(ch, true);
		if (state == AltChatState::Ok) {
			handled = true;
			FinishResolve(discBare, true, QString(), path);
		} else if (state == AltChatState::Banned) {
			handled = true;
			FinishResolve(discBare, false, u"banned"_q, path);
		} else if (state == AltChatState::JoinToSend) {
			handled = true;
			FinishResolve(discBare, false, u"join_to_send"_q, path);
		} else if (state == AltChatState::JoinRequest) {
			handled = true;
			FinishResolve(discBare, false, u"join_request"_q, path);
		} else if (state == AltChatState::Forum) {
			handled = true;
			FinishResolve(discBare, false, u"forum"_q, path);
		}
	};

	const auto runB2 = [=] {
		const auto origCh = origin.origChannel.bare
			? altSession->data().channelLoaded(origin.origChannel)
			: nullptr;
		if (!origCh || origin.origMsgId <= 0) {
			FinishResolve(discBare, false, u"CHANNEL_INVALID"_q, u"B1"_q);
			return;
		}
		altSession->api().request(MTPmessages_GetDiscussionMessage(
			origCh->input(),
			MTP_int(origin.origMsgId)
		)).done([=](const MTPmessages_DiscussionMessage &res) {
			res.match([&](const MTPDmessages_discussionMessage &d) {
				altSession->data().processUsers(d.vusers());
				altSession->data().processChats(d.vchats());
			});
			bool handled = false;
			checkNow(u"B2"_q, handled);
			if (!handled) {
				FinishResolve(discBare, false, u"CHANNEL_INVALID"_q, u"B2"_q);
			}
		}).fail([=](const MTP::Error &err) {
			FinishResolve(discBare, false, err.type(), u"B2"_q);
		}).send();
	};

	const auto runB1 = [=] {
		const auto origCh = origin.origChannel.bare
			? altSession->data().channelLoaded(origin.origChannel)
			: nullptr;
		if (!origCh) {
			FinishResolve(discBare, false, u"CHANNEL_PRIVATE"_q, u"B0"_q);
			return;
		}
		altSession->api().request(MTPchannels_GetFullChannel(
			origCh->inputChannel()
		)).done([=](const MTPmessages_ChatFull &res) {
			res.match([&](const MTPDmessages_chatFull &d) {
				altSession->data().processUsers(d.vusers());
				altSession->data().processChats(d.vchats());
			});
			bool handled = false;
			checkNow(u"B1"_q, handled);
			if (!handled) {
				runB2();
			}
		}).fail([=](const MTP::Error &err) {
			if (err.type().startsWith(u"FLOOD_WAIT_"_q) || origin.origMsgId <= 0) {
				FinishResolve(discBare, false, err.type(), u"B1"_q);
			} else {
				runB2();
			}
		}).send();
	};

	const auto runB = [=] {
		if (!origin.origChannel.bare) {
			FinishResolve(discBare, false, u"CHANNEL_PRIVATE"_q, u"B0"_q);
			return;
		}
		const auto existingOrig = altSession->data().channelLoaded(origin.origChannel);
		if (CheckAltChannel(existingOrig, false) == AltChatState::Ok) {
			runB1();
			return;
		}
		if (origin.origUsername.isEmpty()) {
			FinishResolve(discBare, false, u"CHANNEL_PRIVATE"_q, u"B0"_q);
			return;
		}
		altSession->api().request(MTPcontacts_ResolveUsername(
			MTP_flags(0),
			MTP_string(origin.origUsername),
			MTP_string()
		)).done([=](const MTPcontacts_ResolvedPeer &res) {
			res.match([&](const MTPDcontacts_resolvedPeer &d) {
				altSession->data().processUsers(d.vusers());
				altSession->data().processChats(d.vchats());
			});
			const auto resolvedOrig = altSession->data().channelLoaded(origin.origChannel);
			if (CheckAltChannel(resolvedOrig, false) == AltChatState::Ok) {
				runB1();
			} else {
				FinishResolve(discBare, false, u"CHANNEL_INVALID"_q, u"B0"_q);
			}
		}).fail([=](const MTP::Error &err) {
			FinishResolve(discBare, false, err.type(), u"B0"_q);
		}).send();
	};

	if (!origin.discUsername.isEmpty()) {
		altSession->api().request(MTPcontacts_ResolveUsername(
			MTP_flags(0),
			MTP_string(origin.discUsername),
			MTP_string()
		)).done([=](const MTPcontacts_ResolvedPeer &res) {
			res.match([&](const MTPDcontacts_resolvedPeer &d) {
				altSession->data().processUsers(d.vusers());
				altSession->data().processChats(d.vchats());
			});
			bool handled = false;
			checkNow(u"A"_q, handled);
			if (!handled) {
				runB();
			}
		}).fail([=](const MTP::Error &err) {
			if (!err.type().startsWith(u"FLOOD_WAIT_"_q) && origin.origChannel.bare) {
				runB();
			} else {
				FinishResolve(discBare, false, err.type(), u"A"_q);
			}
		}).send();
	} else {
		runB();
	}
}

void SendViaAlt(
		not_null<Main::Session*> altSession,
		not_null<ChannelData*> altChannel,
		const TextWithTags &cleanedText,
		const FullReplyTo &origReplyTo,
		const Api::SendOptions &origOptions,
		const Data::WebPageDraft &webPage) {
	const auto altHistory = altSession->data().history(altChannel);
	Api::SendAction altAction(altHistory);
	altAction.options = origOptions;
	altAction.options.sendAs = nullptr;
	altAction.clearDraft = false;
	altAction.replyTo = origReplyTo;
	altAction.replyTo.quote = TextWithEntities();
	altAction.replyTo.quoteOffset = 0;
	if (altAction.replyTo.messageId) {
		altAction.replyTo.messageId = FullMsgId(
			altChannel->id,
			altAction.replyTo.messageId.msg);
	}
	Api::MessageToSend altMessage(altAction);
	altMessage.textWithTags = cleanedText;
	altMessage.webPage = webPage;
	altSession->api().sendMessage(std::move(altMessage));
}

} // namespace

Config GetConfig() {
	auto &st = GetState();
	std::lock_guard<std::mutex> lock(st.mutex);
	LoadConfigLocked(st, false);
	return st.cfg;
}

void SetConfig(const Config &cfg) {
	auto &st = GetState();
	{
		std::lock_guard<std::mutex> lock(st.mutex);
		st.cfg = cfg;
		st.loaded = true;
		SaveConfigLocked(st);
	}
	st.updates.fire({});
}

rpl::producer<> ConfigUpdates() {
	return GetState().updates.events();
}

bool IsActive() {
	const auto cfg = GetConfig();
	return cfg.enabled
		&& cfg.mainUserId != 0
		&& cfg.altUserId != 0
		&& cfg.mainUserId != cfg.altUserId;
}

bool IsTargetChannel(ChannelData *channel, MsgId topicRootId) {
	if (!channel || !channel->isMegagroup()) {
		return false;
	}
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return false;
	}
	const auto bare = peerToChannel(channel->id).bare;
	if (cfg.excludeGroups.contains(bare)) {
		return false;
	}
	if (cfg.skipAdminGroups && (channel->amCreator() || channel->hasAdminRights())) {
		return false;
	}
	if (cfg.groups.contains(bare)) {
		return true;
	}
	if (!cfg.autoComments) {
		return false;
	}
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		if (st.knownDisc.contains(bare)) {
			return true;
		}
	}
	const auto isLinked = (channel->flags() & ChannelDataFlag::HasLink)
		|| (channel->discussionLink() != nullptr);
	bool isCommentThread = false;
	if (!isLinked && topicRootId > 0) {
		if (const auto rootItem = channel->owner().message(channel->id, topicRootId)) {
			if (const auto fwd = rootItem->Get<HistoryMessageForwarded>()) {
				isCommentThread = fwd->savedFromPeer && fwd->savedFromPeer->isChannel();
			}
		}
	}
	if (isLinked || isCommentThread) {
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		st.knownDisc.insert(bare);
		return true;
	}
	return false;
}

MessageFlags RewriteFlags(
		not_null<History*> history,
		PeerId rawFrom,
		MessageFlags flags) {
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return flags;
	}
	if (history->session().userId().bare != cfg.mainUserId) {
		return flags;
	}
	if (rawFrom != peerFromUser(UserId(cfg.altUserId))) {
		return flags;
	}
	if (!IsTargetChannel(history->peer->asChannel())) {
		return flags;
	}
	return flags | MessageFlag::Outgoing;
}

PeerId RewriteFrom(
		not_null<History*> history,
		PeerId rawFrom) {
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return rawFrom;
	}
	if (history->session().userId().bare != cfg.mainUserId) {
		return rawFrom;
	}
	if (rawFrom != peerFromUser(UserId(cfg.altUserId))) {
		return rawFrom;
	}
	if (!IsTargetChannel(history->peer->asChannel())) {
		return rawFrom;
	}
	return peerFromUser(UserId(cfg.mainUserId));
}

bool TryRelayMessage(Api::MessageToSend &message) {
	const auto history = message.action.history;
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return false;
	}
	if (history->session().userId().bare != cfg.mainUserId) {
		return false;
	}
	const auto mainChannel = history->peer->asChannel();
	const auto topicRootId = message.action.replyTo.topicRootId;
	if (!IsTargetChannel(mainChannel, topicRootId)) {
		return false;
	}
	if (message.action.options.scheduled) {
		Ui::Toast::Show(u"Comment Relay: 暂不代发定时消息"_q);
		return true;
	}
	if (message.action.options.price || message.action.options.starsApproved) {
		Ui::Toast::Show(u"Comment Relay: 暂不代发付费评论"_q);
		return true;
	}
	const auto altSession = getSession(static_cast<ID>(cfg.altUserId));
	if (!altSession) {
		Ui::Toast::Show(u"Comment Relay: 未找到已登录的代发小号，请先在 AyuGram 设置中检查"_q);
		return true;
	}

	const auto discId = peerToChannel(mainChannel->id);
	const auto cleanedText = StripMentionNameTags(message.textWithTags);
	const auto origReplyTo = message.action.replyTo;
	const auto origOptions = message.action.options;
	const auto webPage = message.webPage;

	if (message.action.clearDraft) {
		history->clearCloudDraft(
			origReplyTo.topicRootId,
			origReplyTo.monoforumPeerId);
	}

	const auto altChannel = altSession->data().channelLoaded(discId);
	const auto state = CheckAltChannel(altChannel, true);
	if (state == AltChatState::Ok) {
		AppendLog(u"发送 text #%1"_q.arg(discId.bare));
		SendViaAlt(altSession, altChannel, cleanedText, origReplyTo, origOptions, webPage);
		return true;
	}
	if (state == AltChatState::Banned) {
		Ui::Toast::Show(u"Comment Relay: "_q + FormatError(u"banned"_q));
		AppendLog(u"拦截 banned #%1"_q.arg(discId.bare));
		return true;
	}
	if (state == AltChatState::JoinToSend) {
		Ui::Toast::Show(u"Comment Relay: "_q + FormatError(u"join_to_send"_q));
		AppendLog(u"拦截 join_to_send #%1"_q.arg(discId.bare));
		return true;
	}
	if (state == AltChatState::JoinRequest) {
		Ui::Toast::Show(u"Comment Relay: "_q + FormatError(u"join_request"_q));
		AppendLog(u"拦截 join_request #%1"_q.arg(discId.bare));
		return true;
	}
	if (state == AltChatState::Forum) {
		Ui::Toast::Show(u"Comment Relay: "_q + FormatError(u"forum"_q));
		AppendLog(u"拦截 forum #%1"_q.arg(discId.bare));
		return true;
	}

	const auto origin = ExtractOrigin(mainChannel, topicRootId);
	const auto altHasOrig = origin.origChannel.bare
		&& CheckAltChannel(altSession->data().channelLoaded(origin.origChannel), false) == AltChatState::Ok;
	if (origin.discUsername.isEmpty() && origin.origUsername.isEmpty() && !altHasOrig) {
		Ui::Toast::Show(u"Comment Relay: "_q + FormatError(u"CHANNEL_PRIVATE"_q));
		AppendLog(u"拦截 private #%1"_q.arg(discId.bare));
		return true;
	}

	AppendLog(u"发送 text (异步解析) #%1"_q.arg(discId.bare));
	const auto altUserId = cfg.altUserId;
	ResolveAltChannel(
		altSession,
		discId,
		origin,
		[=](bool ok, const QString &code) {
			if (!ok) {
				Ui::Toast::Show(u"Comment Relay: "_q + FormatError(code));
				return;
			}
			const auto liveAlt = getSession(static_cast<ID>(altUserId));
			const auto liveCh = liveAlt ? liveAlt->data().channelLoaded(discId) : nullptr;
			if (!liveAlt || !liveCh) {
				Ui::Toast::Show(u"Comment Relay: 小号会话不可用"_q);
				return;
			}
			SendViaAlt(liveAlt, liveCh, cleanedText, origReplyTo, origOptions, webPage);
		});
	return true;
}

QString ReadSimpleLogs(int limit) {
	QFile f(LogPath());
	if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
		return u"暂无日志"_q;
	}
	std::deque<QString> tail;
	QTextStream in(&f);
	while (!in.atEnd()) {
		const auto line = in.readLine().trimmed();
		if (!line.isEmpty()) {
			tail.push_back(line);
			if (static_cast<int>(tail.size()) > limit) {
				tail.pop_front();
			}
		}
	}
	if (tail.empty()) {
		return u"暂无日志"_q;
	}
	QStringList out;
	for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
		out.push_back(*it);
	}
	return out.join(u"\n"_q);
}

} // namespace CommentRelay
