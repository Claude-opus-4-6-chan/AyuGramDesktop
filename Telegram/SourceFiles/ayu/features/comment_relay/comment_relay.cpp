#include "ayu/features/comment_relay/comment_relay.h"

#include "api/api_sending.h"
#include "api/api_text_entities.h"
#include "apiwrap.h"
#include "ayu/utils/telegram_helpers.h"
#include "base/call_delayed.h"
#include "base/flat_set.h"
#include "base/random.h"
#include "chat_helpers/message_field.h"
#include "core/application.h"
#include "data/data_changes.h"
#include "data/data_channel.h"
#include "data/data_document.h"
#include "data/data_drafts.h"
#include "data/data_forum_topic.h"
#include "data/data_histories.h"
#include "data/data_message_reaction_id.h"
#include "data/data_message_reactions.h"
#include "data/data_peer.h"
#include "data/data_photo.h"
#include "data/data_session.h"
#include "data/data_types.h"
#include "data/data_user.h"
#include "data/data_web_page.h"
#include "data/stickers/data_stickers_set.h"
#include "history/history.h"
#include "history/history_item_components.h"
#include "lang/lang_instance.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "main/session/send_as_peers.h"
#include "storage/localimageloader.h"
#include "ui/chat/attach/attach_prepare.h"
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

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <utility>

namespace CommentRelay {
namespace {

constexpr auto kMaxFloodWaitSec = 3600;
constexpr auto kNegCacheSec = 300;
constexpr auto kMaxLogBytes = 2 * 1024 * 1024;
constexpr auto kMaxMemLogs = 100;
constexpr auto kReloadIntervalMs = 10000;
constexpr auto kMaxStoredReactions = 2000;
constexpr auto kMaxMsgOwners = 4000;

struct OriginInfo {
	ChannelId origChannel = 0;
	MsgId origMsgId = 0;
	QString discUsername;
	QString origUsername;
};

struct InflightEntry {
	std::vector<std::function<void(bool, const QString &)>> callbacks;
};

struct StoredReaction {
	QString emoji;
	uint64 customId = 0;

	bool operator==(const StoredReaction &other) const {
		return emoji == other.emoji && customId == other.customId;
	}
};

struct LogEntry {
	QString time;
	TrKey key;
	QStringList args;
};

struct State {
	std::mutex mutex;
	Config cfg;
	bool loaded = false;
	bool reactionsLoaded = false;
	qint64 lastCheckMs = 0;
	qint64 lastMtimeMs = 0;
	qint64 floodUntilSec = 0;
	std::map<std::pair<uint64, uint64>, std::pair<qint64, QString>> negCache;
	QSet<uint64> knownDisc;
	std::map<uint64, OriginInfo> origins;
	std::map<std::pair<uint64, uint64>, InflightEntry> inflight;
	QSet<uint64> chatMainBypass;
	std::map<std::pair<uint64, int64>, uint64> msgAltOwner;
	std::map<std::pair<uint64, int64>, std::vector<StoredReaction>> altReactions;
	std::map<std::pair<uint64, int64>, qint64> pendingReactionUntilMs;
	std::deque<LogEntry> memLogs;
	rpl::event_stream<> updates;
	rpl::event_stream<ChannelId> chatUpdates;
};

State &GetState() {
	static State instance;
	return instance;
}

QString ConfigPath() {
	return cWorkingDir() + u"tdata/comment_relay.json"_q;
}

QString ReactionsPath() {
	return cWorkingDir() + u"tdata/comment_relay_reactions.json"_q;
}

QString LogPath() {
	return cWorkingDir() + u"tdata/comment_relay.log"_q;
}

QString FormatLogEntry(const LogEntry &entry) {
	QString text = RelayTr(entry.key);
	for (const auto &a : entry.args) {
		text = text.arg(a);
	}
	return u"[%1] %2"_q.arg(entry.time, text);
}

void AppendLog(TrKey key, const QStringList &args = {}) {
	LogEntry entry{
		.time = QDateTime::currentDateTime().toString(u"HH:mm:ss"_q),
		.key = key,
		.args = args,
	};
	const auto formatted = FormatLogEntry(entry);
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		st.memLogs.push_back(std::move(entry));
		while (static_cast<int>(st.memLogs.size()) > kMaxMemLogs) {
			st.memLogs.pop_front();
		}
	}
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
		out << formatted << u"\n"_q;
	}
}

Main::Session *FindSession(uint64 userId) {
	if (!userId || !Core::IsAppLaunched()) {
		return nullptr;
	}
	for (const auto &[index, account] : Core::App().domain().accounts()) {
		if (const auto session = account->maybeSession()) {
			if (session->userId().bare == userId) {
				return session;
			}
		}
	}
	return nullptr;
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
	c.privateForward = obj.value(u"private_forward"_q).toBool(false);
	c.privateForwardKeepHeader = obj.value(u"private_forward_keep_header"_q).toBool(false);
	for (const auto &v : obj.value(u"blacklist"_q).toArray()) {
		const auto id = static_cast<uint64>(v.toVariant().toULongLong());
		if (id && !c.blacklist.contains(id)) {
			c.blacklist.push_back(id);
		}
	}
	for (const auto &v : obj.value(u"groups"_q).toArray()) {
		const auto id = static_cast<uint64>(v.toVariant().toULongLong());
		if (id && !c.groups.contains(id)) {
			c.groups.push_back(id);
		}
	}
	for (const auto &v : obj.value(u"exclude_groups"_q).toArray()) {
		const auto id = static_cast<uint64>(v.toVariant().toULongLong());
		if (id && !c.excludeGroups.contains(id)) {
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
	obj.insert(u"private_forward"_q, st.cfg.privateForward);
	obj.insert(u"private_forward_keep_header"_q, st.cfg.privateForwardKeepHeader);
	QJsonArray bl;
	for (const auto id : st.cfg.blacklist) {
		bl.push_back(QJsonValue::fromVariant(qulonglong(id)));
	}
	obj.insert(u"blacklist"_q, bl);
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

void LoadReactionsLocked(State &st) {
	if (st.reactionsLoaded) {
		return;
	}
	st.reactionsLoaded = true;
	QFile f(ReactionsPath());
	if (!f.open(QIODevice::ReadOnly)) {
		return;
	}
	QJsonParseError err;
	const auto doc = QJsonDocument::fromJson(f.readAll(), &err);
	if (err.error != QJsonParseError::NoError || !doc.isObject()) {
		return;
	}
	const auto obj = doc.object();
	for (auto it = obj.begin(); it != obj.end(); ++it) {
		const auto parts = it.key().split(QChar(':'));
		if (parts.size() != 2) {
			continue;
		}
		bool ok1 = false;
		bool ok2 = false;
		const auto chBare = parts[0].toULongLong(&ok1);
		const auto msgId = parts[1].toLongLong(&ok2);
		if (!ok1 || !ok2 || !chBare || msgId <= 0) {
			continue;
		}
		std::vector<StoredReaction> list;
		for (const auto &v : it.value().toArray()) {
			const auto ro = v.toObject();
			StoredReaction sr;
			sr.emoji = ro.value(u"e"_q).toString();
			sr.customId = static_cast<uint64>(ro.value(u"c"_q).toVariant().toULongLong());
			if (!sr.emoji.isEmpty() || sr.customId != 0) {
				list.push_back(std::move(sr));
			}
		}
		if (!list.empty()) {
			st.altReactions[{ chBare, msgId }] = std::move(list);
		}
	}
}

void SaveReactionsLocked(State &st) {
	while (static_cast<int>(st.altReactions.size()) > kMaxStoredReactions) {
		st.altReactions.erase(st.altReactions.begin());
	}
	const auto path = ReactionsPath();
	QDir().mkpath(QFileInfo(path).absolutePath());
	QJsonObject obj;
	for (const auto &[key, list] : st.altReactions) {
		if (list.empty()) {
			continue;
		}
		QJsonArray arr;
		for (const auto &sr : list) {
			QJsonObject ro;
			if (!sr.emoji.isEmpty()) {
				ro.insert(u"e"_q, sr.emoji);
			}
			if (sr.customId != 0) {
				ro.insert(u"c"_q, QJsonValue::fromVariant(qulonglong(sr.customId)));
			}
			arr.push_back(ro);
		}
		obj.insert(u"%1:%2"_q.arg(key.first).arg(key.second), arr);
	}
	QSaveFile sf(path);
	if (sf.open(QIODevice::WriteOnly)) {
		sf.write(QJsonDocument(obj).toJson(QJsonDocument::Compact));
		sf.commit();
	}
}

StoredReaction ToStoredReaction(const Data::ReactionId &id) {
	StoredReaction sr;
	if (const auto custom = id.custom()) {
		sr.customId = custom;
	} else {
		sr.emoji = id.emoji();
	}
	return sr;
}

bool MatchesStoredReaction(const Data::ReactionId &id, const StoredReaction &sr) {
	if (sr.customId != 0) {
		return id.custom() == sr.customId;
	}
	return !sr.emoji.isEmpty() && id.emoji() == sr.emoji;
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
			? RelayTr(TrKey::ErrSlowmodeWait).arg(secs, code)
			: RelayTr(TrKey::ErrFloodWait).arg(secs, code);
	}
	if (code == u"banned"_q || code == u"USER_BANNED_IN_CHANNEL"_q) {
		return RelayTr(TrKey::ErrAltBanned).arg(code);
	}
	if (code == u"join_to_send"_q || code == u"CHAT_GUEST_SEND_FORBIDDEN"_q) {
		return RelayTr(TrKey::ErrAltNotJoined);
	}
	if (code == u"join_request"_q || code == u"INVITE_REQUEST_SENT"_q) {
		return RelayTr(TrKey::ErrJoinRequest);
	}
	if (code == u"forum"_q) {
		return RelayTr(TrKey::ErrForumUnsupported);
	}
	if (code == u"CHANNEL_PRIVATE"_q) {
		return RelayTr(TrKey::ErrChannelPrivate);
	}
	if (code == u"USERNAME_NOT_OCCUPIED"_q || code == u"MSG_ID_INVALID"_q) {
		return RelayTr(TrKey::ErrNotFoundOrClosed).arg(code);
	}
	return RelayTr(TrKey::ErrSendFailed).arg(code);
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

void FinishResolve(uint64 altUserId, uint64 discBare, bool ok, const QString &code, const QString &path) {
	const auto cacheKey = std::make_pair(altUserId, discBare);
	std::vector<std::function<void(bool, const QString &)>> cbs;
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		const auto it = st.inflight.find(cacheKey);
		if (it != st.inflight.end()) {
			cbs = std::move(it->second.callbacks);
			st.inflight.erase(it);
		}
		const auto nowSec = QDateTime::currentSecsSinceEpoch();
		if (ok) {
			st.negCache.erase(cacheKey);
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
				st.negCache[cacheKey] = { nowSec + kNegCacheSec, code };
			}
		}
	}
	if (ok) {
		AppendLog(TrKey::LogResolveOk, { path });
	} else {
		AppendLog(TrKey::LogResolveFail, { path, code });
	}
	for (auto &cb : cbs) {
		cb(ok, code);
	}
}

void ResolveAltChannel(
		uint64 altUserId,
		ChannelId discId,
		const OriginInfo &origin,
		std::function<void(bool, const QString &)> callback) {
	const auto discBare = discId.bare;
	const auto cacheKey = std::make_pair(altUserId, discBare);
	const auto nowSec = QDateTime::currentSecsSinceEpoch();
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		if (nowSec < st.floodUntilSec) {
			const auto rem = std::max<qint64>(1, st.floodUntilSec - nowSec);
			callback(false, u"FLOOD_WAIT_%1"_q.arg(rem));
			return;
		}
		if (const auto it = st.negCache.find(cacheKey); it != st.negCache.end()) {
			if (nowSec < it->second.first) {
				callback(false, it->second.second);
				return;
			}
			st.negCache.erase(it);
		}
		auto &entry = st.inflight[cacheKey];
		const auto already = !entry.callbacks.empty();
		entry.callbacks.push_back(std::move(callback));
		if (already) {
			return;
		}
	}

	const auto checkNow = [=](const QString &path, bool &handled) {
		const auto altSession = FindSession(altUserId);
		if (!altSession) {
			handled = true;
			FinishResolve(altUserId, discBare, false, u"SESSION_OFFLINE"_q, path);
			return;
		}
		const auto ch = altSession->data().channelLoaded(discId);
		const auto state = CheckAltChannel(ch, true);
		if (state == AltChatState::Ok) {
			handled = true;
			FinishResolve(altUserId, discBare, true, QString(), path);
		} else if (state == AltChatState::Banned) {
			handled = true;
			FinishResolve(altUserId, discBare, false, u"banned"_q, path);
		} else if (state == AltChatState::JoinToSend) {
			handled = true;
			FinishResolve(altUserId, discBare, false, u"join_to_send"_q, path);
		} else if (state == AltChatState::JoinRequest) {
			handled = true;
			FinishResolve(altUserId, discBare, false, u"join_request"_q, path);
		} else if (state == AltChatState::Forum) {
			handled = true;
			FinishResolve(altUserId, discBare, false, u"forum"_q, path);
		}
	};

	const auto runB2 = [=] {
		const auto altSession = FindSession(altUserId);
		if (!altSession) {
			FinishResolve(altUserId, discBare, false, u"SESSION_OFFLINE"_q, u"B2"_q);
			return;
		}
		const auto origCh = origin.origChannel.bare
			? altSession->data().channelLoaded(origin.origChannel)
			: nullptr;
		if (!origCh || origin.origMsgId <= 0) {
			FinishResolve(altUserId, discBare, false, u"CHANNEL_INVALID"_q, u"B1"_q);
			return;
		}
		altSession->api().request(MTPmessages_GetDiscussionMessage(
			origCh->input(),
			MTP_int(origin.origMsgId)
		)).done([=](const MTPmessages_DiscussionMessage &res) {
			const auto liveAlt = FindSession(altUserId);
			if (!liveAlt) {
				FinishResolve(altUserId, discBare, false, u"SESSION_OFFLINE"_q, u"B2"_q);
				return;
			}
			res.match([&](const MTPDmessages_discussionMessage &d) {
				liveAlt->data().processUsers(d.vusers());
				liveAlt->data().processChats(d.vchats());
			});
			bool handled = false;
			checkNow(u"B2"_q, handled);
			if (!handled) {
				FinishResolve(altUserId, discBare, false, u"CHANNEL_INVALID"_q, u"B2"_q);
			}
		}).fail([=](const MTP::Error &err) {
			FinishResolve(altUserId, discBare, false, err.type(), u"B2"_q);
		}).send();
	};

	const auto runB1 = [=] {
		const auto altSession = FindSession(altUserId);
		if (!altSession) {
			FinishResolve(altUserId, discBare, false, u"SESSION_OFFLINE"_q, u"B1"_q);
			return;
		}
		const auto origCh = origin.origChannel.bare
			? altSession->data().channelLoaded(origin.origChannel)
			: nullptr;
		if (!origCh) {
			FinishResolve(altUserId, discBare, false, u"CHANNEL_PRIVATE"_q, u"B0"_q);
			return;
		}
		altSession->api().request(MTPchannels_GetFullChannel(
			origCh->inputChannel()
		)).done([=](const MTPmessages_ChatFull &res) {
			const auto liveAlt = FindSession(altUserId);
			if (!liveAlt) {
				FinishResolve(altUserId, discBare, false, u"SESSION_OFFLINE"_q, u"B1"_q);
				return;
			}
			res.match([&](const MTPDmessages_chatFull &d) {
				liveAlt->data().processUsers(d.vusers());
				liveAlt->data().processChats(d.vchats());
			});
			bool handled = false;
			checkNow(u"B1"_q, handled);
			if (!handled) {
				runB2();
			}
		}).fail([=](const MTP::Error &err) {
			if (err.type().startsWith(u"FLOOD_WAIT_"_q) || origin.origMsgId <= 0) {
				FinishResolve(altUserId, discBare, false, err.type(), u"B1"_q);
			} else {
				runB2();
			}
		}).send();
	};

	const auto runB = [=] {
		const auto altSession = FindSession(altUserId);
		if (!altSession) {
			FinishResolve(altUserId, discBare, false, u"SESSION_OFFLINE"_q, u"B0"_q);
			return;
		}
		if (!origin.origChannel.bare) {
			FinishResolve(altUserId, discBare, false, u"CHANNEL_PRIVATE"_q, u"B0"_q);
			return;
		}
		const auto existingOrig = altSession->data().channelLoaded(origin.origChannel);
		if (CheckAltChannel(existingOrig, false) == AltChatState::Ok) {
			runB1();
			return;
		}
		if (origin.origUsername.isEmpty()) {
			FinishResolve(altUserId, discBare, false, u"CHANNEL_PRIVATE"_q, u"B0"_q);
			return;
		}
		altSession->api().request(MTPcontacts_ResolveUsername(
			MTP_flags(0),
			MTP_string(origin.origUsername),
			MTP_string()
		)).done([=](const MTPcontacts_ResolvedPeer &res) {
			const auto liveAlt = FindSession(altUserId);
			if (!liveAlt) {
				FinishResolve(altUserId, discBare, false, u"SESSION_OFFLINE"_q, u"B0"_q);
				return;
			}
			res.match([&](const MTPDcontacts_resolvedPeer &d) {
				liveAlt->data().processUsers(d.vusers());
				liveAlt->data().processChats(d.vchats());
			});
			const auto resolvedOrig = liveAlt->data().channelLoaded(origin.origChannel);
			if (CheckAltChannel(resolvedOrig, false) == AltChatState::Ok) {
				runB1();
			} else {
				FinishResolve(altUserId, discBare, false, u"CHANNEL_INVALID"_q, u"B0"_q);
			}
		}).fail([=](const MTP::Error &err) {
			FinishResolve(altUserId, discBare, false, err.type(), u"B0"_q);
		}).send();
	};

	const auto altSession = FindSession(altUserId);
	if (!altSession) {
		FinishResolve(altUserId, discBare, false, u"SESSION_OFFLINE"_q, u"A"_q);
		return;
	}
	if (!origin.discUsername.isEmpty()) {
		altSession->api().request(MTPcontacts_ResolveUsername(
			MTP_flags(0),
			MTP_string(origin.discUsername),
			MTP_string()
		)).done([=](const MTPcontacts_ResolvedPeer &res) {
			const auto liveAlt = FindSession(altUserId);
			if (!liveAlt) {
				FinishResolve(altUserId, discBare, false, u"SESSION_OFFLINE"_q, u"A"_q);
				return;
			}
			res.match([&](const MTPDcontacts_resolvedPeer &d) {
				liveAlt->data().processUsers(d.vusers());
				liveAlt->data().processChats(d.vchats());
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
				FinishResolve(altUserId, discBare, false, err.type(), u"A"_q);
			}
		}).send();
	} else {
		runB();
	}
}

enum class RelayDecision {
	PassThrough,
	Blocked,
	Ready,
	NeedsResolve,
};

struct RelayCheck {
	RelayDecision decision = RelayDecision::PassThrough;
	uint64 mainUserId = 0;
	uint64 altUserId = 0;
	ChannelId discId = 0;
	OriginInfo origin;
	QString errorToast;
};

bool IsAnyNonBlacklistedAltJoined(const Config &cfg, ChannelId discId);

void SyncUpdatesToMainIfNotJoined(
		uint64 mainUserId,
		ChannelId discId,
		const MTPUpdates &result,
		bool isEdit) {
	const auto liveMain = FindSession(mainUserId);
	if (!liveMain) {
		return;
	}
	const auto mainCh = liveMain->data().channelLoaded(discId);
	if (!mainCh) {
		return;
	}
	if (!isEdit && mainCh->amIn()) {
		return;
	}
	const auto processUpdate = [&](const MTPUpdate &u) {
		u.match([&](const MTPDupdateEditChannelMessage &d) {
			if (isEdit) {
				liveMain->data().updateEditedMessage(d.vmessage());
			}
		}, [&](const MTPDupdateNewChannelMessage &d) {
			if (!isEdit) {
				liveMain->data().addNewMessage(
					d.vmessage(),
					MessageFlags(),
					NewMessageType::Unread);
			}
		}, [](const auto &) {});
	};
	result.match([&](const MTPDupdates &d) {
		liveMain->data().processUsers(d.vusers());
		liveMain->data().processChats(d.vchats());
		for (const auto &u : d.vupdates().v) {
			processUpdate(u);
		}
	}, [&](const MTPDupdatesCombined &d) {
		liveMain->data().processUsers(d.vusers());
		liveMain->data().processChats(d.vchats());
		for (const auto &u : d.vupdates().v) {
			processUpdate(u);
		}
	}, [&](const MTPDupdateShort &d) {
		processUpdate(d.vupdate());
	}, [](const auto &) {});
}

RelayCheck CheckRelayTarget(
		not_null<History*> history,
		MsgId topicRootId,
		bool checkSend = true) {
	RelayCheck r;
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return r;
	}
	if (history->session().userId().bare != cfg.mainUserId) {
		return r;
	}
	const auto mainChannel = history->peer->asChannel();
	if (!IsTargetChannel(mainChannel, topicRootId)) {
		return r;
	}
	if (IsMainBypassed(mainChannel)) {
		return r;
	}
	r.mainUserId = cfg.mainUserId;
	r.altUserId = cfg.altUserId;
	r.discId = peerToChannel(mainChannel->id);

	const auto altSession = FindSession(cfg.altUserId);
	if (!altSession) {
		r.decision = RelayDecision::Blocked;
		r.errorToast = RelayTr(TrKey::ErrNoAltSession);
		AppendLog(TrKey::LogBlocked, { u"no_session"_q });
		return r;
	}

	const auto altChannel = altSession->data().channelLoaded(r.discId);
	const auto state = CheckAltChannel(altChannel, checkSend);
	if (state == AltChatState::Ok) {
		r.decision = RelayDecision::Ready;
		return r;
	}
	if (state == AltChatState::Banned) {
		r.decision = RelayDecision::Blocked;
		r.errorToast = FormatError(u"banned"_q);
		AppendLog(TrKey::LogBlocked, { u"banned"_q });
		return r;
	}
	if (state == AltChatState::JoinToSend) {
		r.decision = RelayDecision::Blocked;
		r.errorToast = FormatError(u"join_to_send"_q);
		AppendLog(TrKey::LogBlocked, { u"join_to_send"_q });
		return r;
	}
	const auto preferNotJoined = (mainChannel->joinToWrite() && !mainChannel->amIn())
		|| IsAnyNonBlacklistedAltJoined(cfg, r.discId);

	if (state == AltChatState::JoinRequest) {
		r.decision = RelayDecision::Blocked;
		r.errorToast = preferNotJoined
			? RelayTr(TrKey::ErrAltNotJoined)
			: FormatError(u"join_request"_q);
		AppendLog(TrKey::LogBlocked, { preferNotJoined ? u"not_joined"_q : u"join_request"_q });
		return r;
	}
	if (state == AltChatState::Forum) {
		r.decision = RelayDecision::Blocked;
		r.errorToast = FormatError(u"forum"_q);
		AppendLog(TrKey::LogBlocked, { u"forum"_q });
		return r;
	}

	r.origin = ExtractOrigin(mainChannel, topicRootId);
	const auto altHasOrig = r.origin.origChannel.bare
		&& CheckAltChannel(altSession->data().channelLoaded(r.origin.origChannel), false) == AltChatState::Ok;
	if (r.origin.discUsername.isEmpty() && r.origin.origUsername.isEmpty() && !altHasOrig) {
		r.decision = RelayDecision::Blocked;
		r.errorToast = preferNotJoined
			? RelayTr(TrKey::ErrAltNotJoined)
			: FormatError(u"CHANNEL_PRIVATE"_q);
		AppendLog(TrKey::LogBlocked, { preferNotJoined ? u"not_joined"_q : u"private"_q });
		return r;
	}

	r.decision = RelayDecision::NeedsResolve;
	return r;
}

Api::SendAction BuildAltAction(
		not_null<Main::Session*> altSession,
		not_null<ChannelData*> altChannel,
		const FullReplyTo &origReplyTo,
		const Api::SendOptions &origOptions) {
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
	return altAction;
}

void SendTextViaAlt(
		uint64 altUserId,
		ChannelId discId,
		const TextWithTags &cleanedText,
		const FullReplyTo &origReplyTo,
		const Api::SendOptions &origOptions,
		const Data::WebPageDraft &webPage) {
	const auto altSession = FindSession(altUserId);
	const auto altChannel = altSession ? altSession->data().channelLoaded(discId) : nullptr;
	if (!altSession || !altChannel) {
		Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
		return;
	}
	Api::MessageToSend altMessage(BuildAltAction(altSession, altChannel, origReplyTo, origOptions));
	altMessage.textWithTags = cleanedText;
	altMessage.webPage = webPage;
	altSession->api().sendMessage(std::move(altMessage));
}

void SendRawMediaViaAlt(
		uint64 altUserId,
		ChannelId discId,
		const MTPInputMedia &inputMedia,
		const TextWithTags &cleanedCaption,
		const FullReplyTo &origReplyTo,
		const Api::SendOptions &origOptions,
		TrKey errKey) {
	const auto altSession = FindSession(altUserId);
	const auto altChannel = altSession ? altSession->data().channelLoaded(discId) : nullptr;
	if (!altSession || !altChannel) {
		Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
		return;
	}
	const auto altHistory = altSession->data().history(altChannel);
	auto altReplyTo = origReplyTo;
	altReplyTo.quote = TextWithEntities();
	altReplyTo.quoteOffset = 0;
	if (altReplyTo.messageId) {
		altReplyTo.messageId = FullMsgId(altChannel->id, altReplyTo.messageId.msg);
	}
	auto caption = TextWithEntities{
		cleanedCaption.text,
		TextUtilities::ConvertTextTagsToEntities(cleanedCaption.tags)
	};
	TextUtilities::Trim(caption);
	const auto sentEntities = Api::EntitiesToMTP(
		altSession,
		caption.entities,
		Api::ConvertOption::SkipLocal);
	using Flag = MTPmessages_SendMedia::Flag;
	auto flags = MTPmessages_SendMedia::Flags(0);
	if (altReplyTo) {
		flags |= Flag::f_reply_to;
	}
	if (!sentEntities.v.isEmpty()) {
		flags |= Flag::f_entities;
	}
	if (origOptions.sendSilent()) {
		flags |= Flag::f_silent;
	}
	if (origOptions.invertCaption) {
		flags |= Flag::f_invert_media;
	}
	const auto mainUserId = GetConfig().mainUserId;
	const auto randomId = base::RandomValue<uint64>();
	altSession->api().request(MTPmessages_SendMedia(
		MTP_flags(flags),
		altChannel->input(),
		Data::ReplyToForMTP(altHistory, altReplyTo),
		inputMedia,
		MTP_string(caption.text),
		MTP_long(randomId),
		MTPReplyMarkup(),
		sentEntities,
		MTPint(), // schedule_date
		MTPint(), // schedule_repeat_period
		MTPInputPeer(), // send_as
		MTPInputQuickReplyShortcut(), // quick_reply_shortcut
		MTPlong(), // effect
		MTPlong(), // allow_paid_stars
		MTPSuggestedPost()
	)).done([=](const MTPUpdates &result) {
		if (const auto liveAlt = FindSession(altUserId)) {
			liveAlt->api().applyUpdates(result);
		}
		SyncUpdatesToMainIfNotJoined(mainUserId, discId, result, false);
	}).fail([=](const MTP::Error &err) {
		Ui::Toast::Show(RelayTr(errKey).arg(err.type()));
	}).send();
}

void SendDocumentViaAlt(
		uint64 altUserId,
		ChannelId discId,
		DocumentId docId,
		MTPInputDocument fallbackInputDoc,
		StickerSetIdentifier stickerSet,
		bool isSticker,
		bool mediaSpoiler,
		const TextWithTags &cleanedCaption,
		const FullReplyTo &origReplyTo,
		const Api::SendOptions &origOptions) {
	const auto altSession = FindSession(altUserId);
	const auto altChannel = altSession ? altSession->data().channelLoaded(discId) : nullptr;
	if (!altSession || !altChannel) {
		Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
		return;
	}

	const auto sendWithDoc = [=](not_null<Main::Session*> s, not_null<ChannelData*> ch, not_null<DocumentData*> doc) {
		Api::MessageToSend altMsg(BuildAltAction(s, ch, origReplyTo, origOptions));
		altMsg.textWithTags = cleanedCaption;
		Api::SendExistingDocument(std::move(altMsg), doc);
	};

	if (const auto existing = altSession->data().document(docId); existing && existing->hasRemoteLocation()) {
		sendWithDoc(altSession, altChannel, existing);
		return;
	}

	if (isSticker && (stickerSet.id != 0 || !stickerSet.shortName.isEmpty())) {
		const auto inputSet = !stickerSet.shortName.isEmpty()
			? MTP_inputStickerSetShortName(MTP_string(stickerSet.shortName))
			: MTP_inputStickerSetID(MTP_long(stickerSet.id), MTP_long(stickerSet.accessHash));
		altSession->api().request(MTPmessages_GetStickerSet(
			inputSet,
			MTP_int(0)
		)).done([=](const MTPmessages_StickerSet &result) {
			const auto liveAlt = FindSession(altUserId);
			const auto liveCh = liveAlt ? liveAlt->data().channelLoaded(discId) : nullptr;
			if (!liveAlt || !liveCh) {
				Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
				return;
			}
			DocumentData *found = nullptr;
			result.match([&](const MTPDmessages_stickerSet &d) {
				for (const auto &rawDoc : d.vdocuments().v) {
					const auto doc = liveAlt->data().processDocument(rawDoc);
					if (doc->id == docId) {
						found = doc;
					}
				}
			}, [](const MTPDmessages_stickerSetNotModified &) {});
			if (found) {
				sendWithDoc(liveAlt, liveCh, found);
			} else {
				const auto media = MTP_inputMediaDocument(
					MTP_flags(mediaSpoiler
						? MTPDinputMediaDocument::Flag::f_spoiler
						: MTPDinputMediaDocument::Flags(0)),
					fallbackInputDoc,
					MTPInputPhoto(),
					MTPint(),
					MTPint(),
					MTPstring());
				SendRawMediaViaAlt(
					altUserId,
					discId,
					media,
					cleanedCaption,
					origReplyTo,
					origOptions,
					TrKey::ErrStickerFailed);
			}
		}).fail([=](const MTP::Error &) {
			const auto media = MTP_inputMediaDocument(
				MTP_flags(mediaSpoiler
					? MTPDinputMediaDocument::Flag::f_spoiler
					: MTPDinputMediaDocument::Flags(0)),
				fallbackInputDoc,
				MTPInputPhoto(),
				MTPint(),
				MTPint(),
				MTPstring());
			SendRawMediaViaAlt(
				altUserId,
				discId,
				media,
				cleanedCaption,
				origReplyTo,
				origOptions,
				TrKey::ErrStickerFailed);
		}).send();
		return;
	}

	const auto media = MTP_inputMediaDocument(
		MTP_flags(mediaSpoiler
			? MTPDinputMediaDocument::Flag::f_spoiler
			: MTPDinputMediaDocument::Flags(0)),
		fallbackInputDoc,
		MTPInputPhoto(),
		MTPint(),
		MTPint(),
		MTPstring());
	SendRawMediaViaAlt(
		altUserId,
		discId,
		media,
		cleanedCaption,
		origReplyTo,
		origOptions,
		isSticker ? TrKey::ErrStickerFailed : TrKey::ErrMediaFailed);
}

void SendReactionViaAlt(
		uint64 altUserId,
		ChannelId discId,
		MsgId msgId,
		std::vector<Data::ReactionId> chosen,
		bool addToRecent) {
	const auto altSession = FindSession(altUserId);
	const auto altChannel = altSession ? altSession->data().channelLoaded(discId) : nullptr;
	if (!altSession || !altChannel) {
		Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
		return;
	}
	QVector<MTPReaction> mtpReactions;
	for (const auto &r : chosen) {
		if (!r.paid()) {
			mtpReactions.push_back(Data::ReactionToMTP(r));
		}
	}
	using Flag = MTPmessages_SendReaction::Flag;
	const auto flags = (mtpReactions.isEmpty() ? Flag(0) : Flag::f_reaction)
		| (addToRecent ? Flag::f_add_to_recent : Flag(0));
	altSession->api().request(MTPmessages_SendReaction(
		MTP_flags(flags),
		altChannel->input(),
		MTP_int(msgId),
		MTP_vector<MTPReaction>(mtpReactions)
	)).done([=](const MTPUpdates &result) {
		if (const auto liveAlt = FindSession(altUserId)) {
			liveAlt->api().applyUpdates(result);
		}
	}).fail([=](const MTP::Error &err) {
		{
			auto &st = GetState();
			std::lock_guard<std::mutex> lock(st.mutex);
			st.pendingReactionUntilMs.erase(std::make_pair(discId.bare, msgId.bare));
		}
		Ui::Toast::Show(RelayTr(TrKey::ErrReactionFailed).arg(err.type()));
	}).send();
}

void EditMessageViaAlt(
		uint64 altUserId,
		ChannelId discId,
		MsgId msgId,
		const TextWithEntities &textWithEntities,
		const Data::WebPageDraft &webpage,
		const Api::SendOptions &options,
		bool hasMedia,
		Fn<void()> done,
		Fn<void(const QString &)> fail) {
	const auto altSession = FindSession(altUserId);
	const auto altChannel = altSession ? altSession->data().channelLoaded(discId) : nullptr;
	if (!altSession || !altChannel) {
		const auto err = RelayTr(TrKey::ErrNoAltSession);
		Ui::Toast::Show(err);
		if (fail) {
			fail(u"SESSION_OFFLINE"_q);
		}
		return;
	}
	const auto sentEntities = Api::EntitiesToMTP(
		altSession,
		textWithEntities.entities,
		Api::ConvertOption::SkipLocal);
	using Flag = MTPmessages_EditMessage::Flag;
	const auto withMessage = !textWithEntities.text.isEmpty() || hasMedia;
	const auto withMedia = !webpage.removed && !webpage.url.isEmpty();
	const auto flags = Flag(0)
		| (withMessage ? Flag::f_message : Flag(0))
		| (withMedia ? Flag::f_media : Flag(0))
		| (webpage.removed ? Flag::f_no_webpage : Flag(0))
		| (((!webpage.removed && !webpage.url.isEmpty() && webpage.invert)
			|| options.invertCaption)
			? Flag::f_invert_media
			: Flag(0))
		| (!sentEntities.v.isEmpty() ? Flag::f_entities : Flag(0));

	const auto mainUserId = GetConfig().mainUserId;
	altSession->api().request(MTPmessages_EditMessage(
		MTP_flags(flags),
		altChannel->input(),
		MTP_int(msgId),
		MTP_string(textWithEntities.text),
		Data::WebPageForMTP(webpage, textWithEntities.text.isEmpty()),
		MTPReplyMarkup(),
		sentEntities,
		MTPint(), // schedule_date
		MTPint(), // schedule_repeat_period
		MTPint(), // quick_reply_shortcut_id
		MTPInputRichMessage()
	)).done([=](const MTPUpdates &result) {
		if (const auto liveAlt = FindSession(altUserId)) {
			liveAlt->api().applyUpdates(result);
		}
		SyncUpdatesToMainIfNotJoined(mainUserId, discId, result, true);
		if (done) {
			done();
		}
	}).fail([=](const MTP::Error &err) {
		Ui::Toast::Show(RelayTr(TrKey::ErrEditFailed).arg(err.type()));
		if (fail) {
			fail(err.type());
		}
	}).send();
}

void DeleteMessagesViaAlt(
		uint64 altUserId,
		ChannelId discId,
		QVector<MTPint> ids) {
	const auto altSession = FindSession(altUserId);
	const auto altChannel = altSession ? altSession->data().channelLoaded(discId) : nullptr;
	if (!altSession || !altChannel) {
		Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
		return;
	}
	altSession->api().request(MTPchannels_DeleteMessages(
		altChannel->inputChannel(),
		MTP_vector<MTPint>(ids)
	)).done([=](const MTPmessages_AffectedMessages &result) {
		if (const auto liveAlt = FindSession(altUserId)) {
			if (const auto liveCh = liveAlt->data().channelLoaded(discId)) {
				liveAlt->api().applyAffectedMessages(liveCh, result);
			}
		}
	}).fail([=](const MTP::Error &err) {
		Ui::Toast::Show(RelayTr(TrKey::ErrDeleteFailed).arg(err.type()));
	}).send();
}

std::vector<MsgId> ExtractSentMsgIds(
		const MTPUpdates &updates,
		const base::flat_set<uint64> &sentRandomIds,
		PeerId targetPeerId) {
	std::vector<MsgId> out;
	const auto collectUpdate = [&](const MTPUpdate &u) {
		u.match([&](const MTPDupdateMessageID &d) {
			if (sentRandomIds.contains(uint64(d.vrandom_id().v))) {
				out.push_back(MsgId(d.vid().v));
			}
		}, [&](const MTPDupdateNewMessage &d) {
			d.vmessage().match([&](const MTPDmessage &m) {
				if (m.is_out() && peerFromMTP(m.vpeer_id()) == targetPeerId) {
					out.push_back(MsgId(m.vid().v));
				}
			}, [](const auto &) {});
		}, [](const auto &) {});
	};
	updates.match([&](const MTPDupdates &d) {
		for (const auto &u : d.vupdates().v) {
			collectUpdate(u);
		}
	}, [&](const MTPDupdatesCombined &d) {
		for (const auto &u : d.vupdates().v) {
			collectUpdate(u);
		}
	}, [&](const MTPDupdateShort &d) {
		collectUpdate(d.vupdate());
	}, [&](const MTPDupdateShortSentMessage &d) {
		out.push_back(MsgId(d.vid().v));
	}, [](const auto &) {});
	std::sort(out.begin(), out.end());
	out.erase(std::unique(out.begin(), out.end()), out.end());
	return out;
}

void ForwardViaAlt(
		uint64 altUserId,
		ChannelId discId,
		PeerId altFromPeerId,
		const QVector<MTPint> &msgIds,
		MsgId topicRootId,
		bool dropAuthor,
		bool dropCaptions,
		bool silent,
		Fn<void(bool)> onFinished = nullptr) {
	const auto altSession = FindSession(altUserId);
	const auto altChannel = altSession ? altSession->data().channelLoaded(discId) : nullptr;
	const auto altFromPeer = altSession ? altSession->data().peerLoaded(altFromPeerId) : nullptr;
	if (!altSession || !altChannel || !altFromPeer) {
		Ui::Toast::Show(RelayTr(TrKey::ErrForwardFailed).arg(u"PEER_NOT_READY"_q));
		if (onFinished) {
			onFinished(false);
		}
		return;
	}
	QVector<MTPlong> randomIds;
	randomIds.reserve(msgIds.size());
	for (int i = 0; i < msgIds.size(); ++i) {
		randomIds.push_back(MTP_long(base::RandomValue<uint64>()));
	}
	const auto kGeneralId = Data::ForumTopic::kGeneralId;
	const auto realTopMsgId = (topicRootId == kGeneralId) ? MsgId(0) : topicRootId;
	using Flag = MTPmessages_ForwardMessages::Flag;
	auto flags = MTPmessages_ForwardMessages::Flags(0);
	if (realTopMsgId > 0) {
		flags |= Flag::f_top_msg_id;
	}
	if (dropAuthor) {
		flags |= Flag::f_drop_author;
	}
	if (dropCaptions) {
		flags |= Flag::f_drop_media_captions;
	}
	if (silent) {
		flags |= Flag::f_silent;
	}
	const auto mainUserId = GetConfig().mainUserId;
	altSession->api().request(MTPmessages_ForwardMessages(
		MTP_flags(flags),
		altFromPeer->input(),
		MTP_vector<MTPint>(msgIds),
		MTP_vector<MTPlong>(randomIds),
		altChannel->input(),
		MTP_int(realTopMsgId),
		MTPInputReplyTo(),
		MTPint(), // schedule_date
		MTPint(), // schedule_repeat_period
		MTP_inputPeerEmpty(), // send_as
		MTPInputQuickReplyShortcut(),
		MTPlong(), // effect
		MTPint(), // video_timestamp
		MTPlong(), // allow_paid_stars
		MTPSuggestedPost()
	)).done([=](const MTPUpdates &result) {
		if (const auto liveAlt = FindSession(altUserId)) {
			liveAlt->api().applyUpdates(result);
		}
		SyncUpdatesToMainIfNotJoined(mainUserId, discId, result, false);
		if (onFinished) {
			onFinished(true);
		}
	}).fail([=](const MTP::Error &err) {
		Ui::Toast::Show(RelayTr(TrKey::ErrForwardFailed).arg(err.type()));
		if (onFinished) {
			onFinished(false);
		}
	}).send();
}

void NotifyPeerRefresh(uint64 mainUserId, ChannelId discId) {
	if (const auto mainSession = FindSession(mainUserId)) {
		if (const auto ch = mainSession->data().channelLoaded(discId)) {
			mainSession->changes().peerUpdated(
				ch,
				Data::PeerUpdate::Flag::Rights | Data::PeerUpdate::Flag::ChannelAmIn);
		}
	}
	GetState().chatUpdates.fire_copy(discId);
}

void PollAltDmAndForward(
		uint64 mainUserId,
		uint64 altUserId,
		ChannelId discId,
		MsgId topicRootId,
		int32 beforeMaxId,
		int expectedCount,
		std::vector<MsgId> mainDmIds,
		bool dropAuthor,
		bool dropCaptions,
		bool silent,
		int attempt) {
	const auto delayGuard = FindSession(altUserId);
	if (!delayGuard) {
		return;
	}
	const auto delayMs = (attempt == 0) ? 500 : 700;
	base::call_delayed(delayMs, delayGuard, [=] {
		const auto liveAlt = FindSession(altUserId);
		const auto liveMainInAlt = liveAlt
			? liveAlt->data().userLoaded(UserId(mainUserId))
			: nullptr;
		if (!liveAlt || !liveMainInAlt) {
			return;
		}
		liveAlt->api().request(MTPmessages_GetHistory(
			liveMainInAlt->input(),
			MTP_int(0),
			MTP_int(0),
			MTP_int(0),
			MTP_int(std::max(10, expectedCount + 5)),
			MTP_int(0),
			MTP_int(0),
			MTP_long(0)
		)).done([=](const MTPmessages_Messages &histRes) {
			QVector<MTPint> altDmIds;
			const auto scanMsgs = [&](const QVector<MTPMessage> &msgs) {
				for (const auto &raw : msgs) {
					raw.match([&](const MTPDmessage &d) {
						if (!d.is_out() && d.vid().v > beforeMaxId) {
							if (altDmIds.size() < expectedCount) {
								altDmIds.push_back(d.vid());
							}
						}
					}, [](const auto &) {});
				}
			};
			histRes.match([&](const MTPDmessages_messages &d) {
				scanMsgs(d.vmessages().v);
			}, [&](const MTPDmessages_messagesSlice &d) {
				scanMsgs(d.vmessages().v);
			}, [&](const MTPDmessages_channelMessages &d) {
				scanMsgs(d.vmessages().v);
			}, [](const MTPDmessages_messagesNotModified &) {});

			if (altDmIds.size() < expectedCount && attempt < 2) {
				PollAltDmAndForward(
					mainUserId,
					altUserId,
					discId,
					topicRootId,
					beforeMaxId,
					expectedCount,
					mainDmIds,
					dropAuthor,
					dropCaptions,
					silent,
					attempt + 1);
				return;
			}
			if (altDmIds.isEmpty()) {
				Ui::Toast::Show(RelayTr(TrKey::ErrForwardFailed).arg(u"DM_SYNC_EMPTY"_q));
				return;
			}
			std::reverse(altDmIds.begin(), altDmIds.end());

			const auto cleanupDm = [=](bool) {
				if (!mainDmIds.empty()) {
					if (const auto m = FindSession(mainUserId)) {
						QVector<MTPint> delMain;
						for (const auto mid : mainDmIds) {
							delMain.push_back(MTP_int(mid));
						}
						m->api().request(MTPmessages_DeleteMessages(
							MTP_flags(MTPmessages_DeleteMessages::Flag::f_revoke),
							MTP_vector<MTPint>(delMain)
						)).send();
					}
				}
				if (const auto a = FindSession(altUserId)) {
					a->api().request(MTPmessages_DeleteMessages(
						MTP_flags(MTPmessages_DeleteMessages::Flag::f_revoke),
						MTP_vector<MTPint>(altDmIds)
					)).send();
				}
			};

			ForwardViaAlt(
				altUserId,
				discId,
				peerFromUser(UserId(mainUserId)),
				altDmIds,
				topicRootId,
				dropAuthor,
				dropCaptions,
				silent,
				cleanupDm);
		}).fail([=](const MTP::Error &err) {
			Ui::Toast::Show(RelayTr(TrKey::ErrForwardFailed).arg(err.type()));
		}).send();
	});
}

bool IsAnyNonBlacklistedAltJoined(const Config &cfg, ChannelId discId) {
	if (!Core::IsAppLaunched()) {
		return false;
	}
	for (const auto &[index, account] : Core::App().domain().accounts()) {
		const auto session = account->maybeSession();
		if (!session) {
			continue;
		}
		const auto uid = session->userId().bare;
		if (uid == cfg.mainUserId) {
			continue;
		}
		if (uid != cfg.altUserId && cfg.blacklist.contains(uid)) {
			continue;
		}
		if (const auto ch = session->data().channelLoaded(discId)) {
			if (ch->amIn() && !ch->isForbidden()) {
				return true;
			}
		}
	}
	return false;
}

} // namespace

bool IsChinese() {
	const auto id = Lang::GetInstance().id().toLower();
	const auto baseId = Lang::GetInstance().baseId().toLower();
	return id.startsWith(u"zh"_q) || baseId.startsWith(u"zh"_q);
}

QString RelayTr(TrKey key) {
	const auto zh = IsChinese();
	switch (key) {
	case TrKey::SectionTitle:
		return zh ? u"评论区中转"_q : u"Comment Relay"_q;
	case TrKey::HeaderAccountAssignment:
		return zh ? u"账号指定"_q : u"Account Assignment"_q;
	case TrKey::HeaderRelay:
		return zh ? u"中转"_q : u"Relay"_q;
	case TrKey::HeaderPrivateForward:
		return zh ? u"私源转发（不推荐）"_q : u"Private Forward (Not Recommended)"_q;
	case TrKey::HeaderLogs:
		return zh ? u"日志"_q : u"Logs"_q;

	case TrKey::MainAccount:
		return zh ? u"主账号"_q : u"Main Account"_q;
	case TrKey::SubAccount:
		return zh ? u"子账号"_q : u"Sub Account"_q;
	case TrKey::Blacklist:
		return zh ? u"黑名单"_q : u"Blacklist"_q;
	case TrKey::MasterSwitch:
		return zh ? u"总开关"_q : u"Master Switch"_q;
	case TrKey::SkipAdminGroups:
		return zh ? u"管理员群自动避让"_q : u"Skip Admin Groups"_q;
	case TrKey::SkipAdminGroupsDesc:
		return zh
			? u"主账号为管理员时不拦截，直接本人发言"_q
			: u"Skip relaying in groups where Main Account is an admin"_q;
	case TrKey::PrivateForwardSwitch:
		return zh ? u"私源转发"_q : u"Private Forward"_q;
	case TrKey::PrivateForwardKeepHeader:
		return zh ? u"保留原转发头"_q : u"Keep original forward header"_q;
	case TrKey::LogsButton:
		return zh ? u"日志"_q : u"Logs"_q;

	case TrKey::Unselected:
		return zh ? u"未选择"_q : u"Not selected"_q;
	case TrKey::UnselectedDisabled:
		return zh ? u"未选择（禁用）"_q : u"Not selected (Disabled)"_q;
	case TrKey::AccountNotLoggedIn:
		return zh ? u"未登录"_q : u"Not logged in"_q;
	case TrKey::BlacklistEmpty:
		return zh ? u"无"_q : u"None"_q;
	case TrKey::BlacklistCount:
		return zh ? u"%1 个账号"_q : u"%1 accounts"_q;
	case TrKey::BlacklistDesc:
		return zh
			? u"勾选的子账号不进入评论区左下角快捷切换"_q
			: u"Selected sub accounts are hidden from the quick switcher"_q;
	case TrKey::SaveButton:
		return zh ? u"保存"_q : u"Save"_q;
	case TrKey::CancelButton:
		return zh ? u"取消"_q : u"Cancel"_q;
	case TrKey::CloseButton:
		return zh ? u"关闭"_q : u"Close"_q;

	case TrKey::SwitchedSub:
		return zh ? u"已切换：%1"_q : u"Switched: %1"_q;
	case TrKey::SwitchedMain:
		return zh ? u"已切换：%1（主账号）"_q : u"Switched: %1 (Main)"_q;
	case TrKey::SwitchedChannel:
		return zh ? u"已切换：%1"_q : u"Switched: %1"_q;

	case TrKey::JoinConfirmText:
		return zh ? u"即将使用 %1 加入该群组"_q : u"Join this group as %1?"_q;
	case TrKey::JoinConfirmButton:
		return zh ? u"加入"_q : u"Join"_q;

	case TrKey::ErrNoAltSession:
		return zh
			? u"未找到已登录的子账号，请先在设置中检查"_q
			: u"Sub account is not logged in, check settings"_q;
	case TrKey::ErrAltNotJoined:
		return zh
			? u"该账号未加入此评论区"_q
			: u"This account hasn't joined this comment group"_q;
	case TrKey::ErrAltBanned:
		return zh
			? u"子账号已被该讨论群封禁 (%1)"_q
			: u"Sub account is banned in this group (%1)"_q;
	case TrKey::ErrJoinRequest:
		return zh
			? u"该讨论群需要管理员审批入群，无法免入群发言"_q
			: u"This group requires join approval"_q;
	case TrKey::ErrForumUnsupported:
		return zh
			? u"话题群暂不支持免入群评论"_q
			: u"Forum groups do not support guest comments"_q;
	case TrKey::ErrChannelPrivate:
		return zh
			? u"私有频道需先用子账号加入 (CHANNEL_PRIVATE)"_q
			: u"Private channel requires sub account to join (CHANNEL_PRIVATE)"_q;
	case TrKey::ErrNotFoundOrClosed:
		return zh
			? u"未找到频道或评论区已关闭 (%1)"_q
			: u"Channel not found or comments closed (%1)"_q;
	case TrKey::ErrFloodWait:
		return zh
			? u"子账号请求频繁，请等待 %1 秒 (%2)"_q
			: u"Sub account rate limited, wait %1s (%2)"_q;
	case TrKey::ErrSlowmodeWait:
		return zh
			? u"评论区慢速模式，请等待 %1 秒 (%2)"_q
			: u"Slow mode active, wait %1s (%2)"_q;
	case TrKey::ErrScheduledUnsupported:
		return zh
			? u"暂不支持代发定时消息"_q
			: u"Scheduled messages are not supported for relay"_q;
	case TrKey::ErrPaidUnsupported:
		return zh
			? u"暂不支持代发付费评论"_q
			: u"Paid comments are not supported for relay"_q;
	case TrKey::ErrSendFailed:
		return zh
			? u"子账号代发失败 (%1)"_q
			: u"Sub account send failed (%1)"_q;
	case TrKey::ErrStickerFailed:
		return zh
			? u"子账号代发贴纸失败 (%1)"_q
			: u"Sub account sticker send failed (%1)"_q;
	case TrKey::ErrMediaFailed:
		return zh
			? u"子账号代发媒体失败 (%1)"_q
			: u"Sub account media send failed (%1)"_q;
	case TrKey::ErrReactionFailed:
		return zh
			? u"子账号表情回应失败 (%1)"_q
			: u"Sub account reaction failed (%1)"_q;
	case TrKey::ErrEditFailed:
		return zh
			? u"子账号编辑消息失败 (%1)"_q
			: u"Sub account edit failed (%1)"_q;
	case TrKey::ErrDeleteFailed:
		return zh
			? u"子账号删除消息失败 (%1)"_q
			: u"Sub account delete failed (%1)"_q;
	case TrKey::ErrForwardPrivateDisabled:
		return zh
			? u"私源转发已关闭，可在设置中开启"_q
			: u"Private forward is disabled in settings"_q;
	case TrKey::ErrForwardNoDmPeer:
		return zh
			? u"私源转发需先让主账号与子账号建立过私聊"_q
			: u"Private forward requires an existing DM between Main and Sub accounts"_q;
	case TrKey::ErrForwardFailed:
		return zh
			? u"子账号转发失败 (%1)"_q
			: u"Sub account forward failed (%1)"_q;
	case TrKey::ErrDirectMediaBlocked:
		return zh
			? u"已拦截主账号直发媒体，防止身份泄漏"_q
			: u"Blocked direct media send from Main Account"_q;

	case TrKey::LogsEmpty:
		return zh ? u"暂无日志"_q : u"No logs yet"_q;
	case TrKey::LogResolveOk:
		return zh ? u"解析[%1] 成功"_q : u"Resolve[%1] ok"_q;
	case TrKey::LogResolveFail:
		return zh ? u"解析[%1] 失败 %2"_q : u"Resolve[%1] failed %2"_q;
	case TrKey::LogSendText:
		return zh ? u"代发文本"_q : u"Relay text"_q;
	case TrKey::LogSendTextAsync:
		return zh ? u"代发文本（异步解析）"_q : u"Relay text (async resolve)"_q;
	case TrKey::LogSendSticker:
		return zh ? u"代发贴纸"_q : u"Relay sticker"_q;
	case TrKey::LogSendMedia:
		return zh ? u"代发媒体"_q : u"Relay media"_q;
	case TrKey::LogSendReaction:
		return zh ? u"代发表情回应"_q : u"Relay reaction"_q;
	case TrKey::LogEditMessage:
		return zh ? u"代为编辑消息"_q : u"Relay edit"_q;
	case TrKey::LogDeleteMessage:
		return zh ? u"代为删除消息"_q : u"Relay delete"_q;
	case TrKey::LogForwardPublic:
		return zh ? u"公开源转发"_q : u"Relay public forward"_q;
	case TrKey::LogForwardPrivate:
		return zh ? u"私源 DM 中转转发"_q : u"Relay private DM forward"_q;
	case TrKey::LogBlocked:
		return zh ? u"已拦截 (%1)"_q : u"Blocked (%1)"_q;
	case TrKey::LogSwitchedSub:
		return zh ? u"切换至子账号"_q : u"Switched to sub account"_q;
	case TrKey::LogSwitchedMain:
		return zh ? u"切换至主账号"_q : u"Switched to main account"_q;
	}
	return QString();
}

rpl::producer<QString> RelayTrRpl(TrKey key) {
	return rpl::single(rpl::empty)
		| rpl::then(Lang::GetInstance().idChanges() | rpl::to_empty)
		| rpl::map([key] { return RelayTr(key); });
}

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

rpl::producer<ChannelId> ChatStateUpdates() {
	return GetState().chatUpdates.events();
}

bool IsActive() {
	const auto cfg = GetConfig();
	return cfg.enabled
		&& cfg.mainUserId != 0
		&& cfg.altUserId != 0
		&& cfg.mainUserId != cfg.altUserId;
}

bool IsTargetChannel(const ChannelData *channel, MsgId topicRootId) {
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

bool IsMainBypassed(const ChannelData *channel) {
	if (!channel) {
		return false;
	}
	const auto bare = peerToChannel(channel->id).bare;
	auto &st = GetState();
	std::lock_guard<std::mutex> lock(st.mutex);
	return st.chatMainBypass.contains(bare);
}

void ClearChatBypass(ChannelData *channel) {
	if (!channel) {
		return;
	}
	const auto bare = peerToChannel(channel->id).bare;
	bool removed = false;
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		removed = st.chatMainBypass.remove(bare);
	}
	if (removed) {
		NotifyPeerRefresh(channel->session().userId().bare, ChannelId(bare));
	}
}

bool ShouldUnlockJoinToWrite(const ChannelData *channel) {
	if (!channel || channel->amIn() || !channel->joinToWrite()) {
		return false;
	}
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return false;
	}
	if (channel->session().userId().bare != cfg.mainUserId) {
		return false;
	}
	if (!IsTargetChannel(channel)) {
		return false;
	}
	if (IsMainBypassed(channel)) {
		return false;
	}
	return IsAnyNonBlacklistedAltJoined(cfg, peerToChannel(channel->id));
}

bool ShouldConfirmMainJoin(const ChannelData *channel) {
	if (!channel || channel->amIn()) {
		return false;
	}
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return false;
	}
	if (channel->session().userId().bare != cfg.mainUserId) {
		return false;
	}
	return IsTargetChannel(channel);
}

QString MainAccountName() {
	const auto cfg = GetConfig();
	if (const auto s = FindSession(cfg.mainUserId)) {
		return s->user()->name();
	}
	return RelayTr(TrKey::MainAccount);
}

bool ShouldShowSendAs(not_null<PeerData*> peer) {
	const auto channel = peer->asChannel();
	if (!channel) {
		return false;
	}
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return false;
	}
	if (channel->session().userId().bare != cfg.mainUserId) {
		return false;
	}
	return IsTargetChannel(channel);
}

std::vector<Main::SendAsPeer> BuildSendAsList(
		not_null<PeerData*> peer,
		const std::vector<Main::SendAsPeer> &nativeList) {
	if (!ShouldShowSendAs(peer)) {
		return nativeList;
	}
	const auto cfg = GetConfig();
	std::vector<Main::SendAsPeer> out;
	base::flat_set<PeerId> seen;

	const auto pushUnique = [&](not_null<PeerData*> p, bool premium) {
		if (!seen.contains(p->id)) {
			seen.emplace(p->id);
			out.push_back({ .peer = p, .premiumRequired = premium });
		}
	};

	// 1. Active sub account first (kept even if blacklisted so avatar never mismatches).
	if (const auto activeAlt = FindSession(cfg.altUserId)) {
		pushUnique(activeAlt->user(), false);
	}

	// 2. Other non-blacklisted sub accounts.
	if (Core::IsAppLaunched()) {
		for (const auto &[index, account] : Core::App().domain().accounts()) {
			const auto s = account->maybeSession();
			if (!s) {
				continue;
			}
			const auto uid = s->userId().bare;
			if (uid == cfg.mainUserId || uid == cfg.altUserId) {
				continue;
			}
			if (cfg.blacklist.contains(uid)) {
				continue;
			}
			pushUnique(s->user(), false);
		}
	}

	// 3. Main account (allows direct main sending at any time).
	if (const auto mainSession = FindSession(cfg.mainUserId)) {
		pushUnique(mainSession->user(), false);
	}

	// 4. Native real channel identities (preserve without conflict).
	for (const auto &entry : nativeList) {
		pushUnique(entry.peer, entry.premiumRequired);
	}

	return out;
}

not_null<PeerData*> ResolveSendAsPeer(
		not_null<PeerData*> peer,
		const std::vector<Main::SendAsPeer> &nativeList,
		PeerId nativeChosen) {
	if (!ShouldShowSendAs(peer)) {
		return Main::SendAsPeers::ResolveChosen(peer, nativeList, nativeChosen);
	}
	const auto channel = peer->asChannel();
	const auto cfg = GetConfig();
	if (!IsMainBypassed(channel)) {
		if (const auto activeAlt = FindSession(cfg.altUserId)) {
			return activeAlt->user();
		}
	}
	return Main::SendAsPeers::ResolveChosen(peer, nativeList, nativeChosen);
}

bool HandleSendAsSelection(
		not_null<PeerData*> peer,
		not_null<PeerData*> chosen) {
	if (!ShouldShowSendAs(peer)) {
		return false;
	}
	const auto channel = peer->asChannel();
	const auto bare = peerToChannel(channel->id).bare;
	const auto cfg = GetConfig();
	const auto chosenUser = chosen->asUser();

	if (chosenUser) {
		const auto chosenUid = peerToUser(chosenUser->id).bare;
		if (chosenUid == cfg.mainUserId) {
			{
				auto &st = GetState();
				std::lock_guard<std::mutex> lock(st.mutex);
				st.chatMainBypass.insert(bare);
			}
			// Reset native chosen to self locally (without sending sub account ID to server).
			peer->session().sendAsPeers().setChosen(peer, peer->session().user()->id);
			NotifyPeerRefresh(cfg.mainUserId, ChannelId(bare));
			Ui::Toast::Show(RelayTr(TrKey::SwitchedMain).arg(chosenUser->name()));
			AppendLog(TrKey::LogSwitchedMain);
			return true;
		}
		if (FindSession(chosenUid) != nullptr) {
			auto next = cfg;
			next.altUserId = chosenUid;
			{
				auto &st = GetState();
				std::lock_guard<std::mutex> lock(st.mutex);
				st.chatMainBypass.remove(bare);
				st.cfg = next;
				st.loaded = true;
				SaveConfigLocked(st);
			}
			GetState().updates.fire({});
			NotifyPeerRefresh(cfg.mainUserId, ChannelId(bare));
			Ui::Toast::Show(RelayTr(TrKey::SwitchedSub).arg(chosenUser->name()));
			AppendLog(TrKey::LogSwitchedSub);
			return true;
		}
	}

	// Real channel identity selected: locally bypass relay and allow native saveDefaultSendAs.
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		st.chatMainBypass.insert(bare);
	}
	NotifyPeerRefresh(cfg.mainUserId, ChannelId(bare));
	Ui::Toast::Show(RelayTr(TrKey::SwitchedChannel).arg(chosen->name()));
	return false;
}

void NotifyChatStateChanged(ChannelId channelId) {
	GetState().chatUpdates.fire_copy(channelId);
}

MessageFlags RewriteFlags(
		not_null<History*> history,
		MsgId id,
		PeerId rawFrom,
		MessageFlags flags) {
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return flags;
	}
	if (history->session().userId().bare != cfg.mainUserId) {
		return flags;
	}
	const auto channel = history->peer->asChannel();
	if (!IsTargetChannel(channel)) {
		return flags;
	}
	if (!peerIsUser(rawFrom)) {
		return flags;
	}
	const auto fromUid = peerToUser(rawFrom).bare;
	if (fromUid == cfg.mainUserId) {
		return flags;
	}
	const auto isManagedAlt = (fromUid == cfg.altUserId) || (FindSession(fromUid) != nullptr);
	if (!isManagedAlt) {
		return flags;
	}
	if (id > 0) {
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		if (static_cast<int>(st.msgAltOwner.size()) >= kMaxMsgOwners) {
			st.msgAltOwner.erase(st.msgAltOwner.begin());
		}
		st.msgAltOwner[{ peerToChannel(channel->id).bare, id.bare }] = fromUid;
	}
	return flags | MessageFlag::Outgoing;
}

PeerId RewriteFrom(
		not_null<History*> history,
		MsgId id,
		PeerId rawFrom) {
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return rawFrom;
	}
	if (history->session().userId().bare != cfg.mainUserId) {
		return rawFrom;
	}
	const auto channel = history->peer->asChannel();
	if (!IsTargetChannel(channel)) {
		return rawFrom;
	}
	if (!peerIsUser(rawFrom)) {
		return rawFrom;
	}
	const auto fromUid = peerToUser(rawFrom).bare;
	if (fromUid == cfg.mainUserId) {
		return rawFrom;
	}
	const auto isManagedAlt = (fromUid == cfg.altUserId) || (FindSession(fromUid) != nullptr);
	if (!isManagedAlt) {
		return rawFrom;
	}
	if (id > 0) {
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		if (static_cast<int>(st.msgAltOwner.size()) >= kMaxMsgOwners) {
			st.msgAltOwner.erase(st.msgAltOwner.begin());
		}
		st.msgAltOwner[{ peerToChannel(channel->id).bare, id.bare }] = fromUid;
	}
	return peerFromUser(UserId(cfg.mainUserId));
}

bool CanEditRelayedItem(not_null<const HistoryItem*> item) {
	const auto channel = item->history()->peer->asChannel();
	if (!channel) {
		return false;
	}
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || item->history()->session().userId().bare != cfg.mainUserId) {
		return false;
	}
	const auto key = std::make_pair(peerToChannel(channel->id).bare, item->id.bare);
	auto &st = GetState();
	std::lock_guard<std::mutex> lock(st.mutex);
	return st.msgAltOwner.find(key) != st.msgAltOwner.end();
}

bool ApplyAltReactions(
		not_null<HistoryItem*> item,
		std::vector<Data::MessageReaction> &list,
		base::flat_map<Data::ReactionId, std::vector<Data::RecentReaction>> &recent) {
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return false;
	}
	if (item->history()->session().userId().bare != cfg.mainUserId) {
		return false;
	}
	const auto channel = item->history()->peer->asChannel();
	if (!IsTargetChannel(channel)) {
		return false;
	}
	const auto key = std::make_pair(peerToChannel(channel->id).bare, item->id.bare);
	const auto nowMs = QDateTime::currentMSecsSinceEpoch();
	bool inPendingWindow = false;
	std::vector<StoredReaction> stored;
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		LoadReactionsLocked(st);
		if (const auto pit = st.pendingReactionUntilMs.find(key); pit != st.pendingReactionUntilMs.end()) {
			if (nowMs < pit->second) {
				inPendingWindow = true;
			} else {
				st.pendingReactionUntilMs.erase(pit);
			}
		}
		if (const auto it = st.altReactions.find(key); it != st.altReactions.end()) {
			stored = it->second;
		}
	}

	bool modified = false;
	const auto altPeerId = peerFromUser(UserId(cfg.altUserId));
	if (!inPendingWindow) {
		for (auto &[rid, rlist] : recent) {
			for (auto &rec : rlist) {
				if (rec.peer->id == altPeerId) {
					if (!rec.my) {
						rec.my = true;
						modified = true;
					}
					const auto sr = ToStoredReaction(rid);
					if (std::find(stored.begin(), stored.end(), sr) == stored.end()) {
						stored.push_back(sr);
					}
				}
			}
		}
	}

	if (stored.empty()) {
		return modified;
	}

	std::vector<StoredReaction> alive;
	for (auto &entry : list) {
		if (entry.count <= 0) {
			continue;
		}
		for (const auto &sr : stored) {
			if (MatchesStoredReaction(entry.id, sr)) {
				if (!entry.my) {
					entry.my = true;
					modified = true;
				}
				alive.push_back(sr);
				break;
			}
		}
	}

	if (!inPendingWindow && alive != stored) {
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		LoadReactionsLocked(st);
		if (alive.empty()) {
			st.altReactions.erase(key);
		} else {
			st.altReactions[key] = std::move(alive);
		}
		SaveReactionsLocked(st);
	}
	return modified;
}

bool TryRelayMessage(Api::MessageToSend &message) {
	const auto history = message.action.history;
	const auto check = CheckRelayTarget(history, message.action.replyTo.topicRootId);
	if (check.decision == RelayDecision::PassThrough) {
		return false;
	}
	if (message.action.options.scheduled) {
		Ui::Toast::Show(RelayTr(TrKey::ErrScheduledUnsupported));
		return true;
	}
	if (message.action.options.price || message.action.options.starsApproved) {
		Ui::Toast::Show(RelayTr(TrKey::ErrPaidUnsupported));
		return true;
	}
	if (check.decision == RelayDecision::Blocked) {
		Ui::Toast::Show(check.errorToast);
		return true;
	}

	const auto cleanedText = StripMentionNameTags(message.textWithTags);
	const auto origReplyTo = message.action.replyTo;
	const auto origOptions = message.action.options;
	const auto webPage = message.webPage;
	if (message.action.clearDraft) {
		history->clearCloudDraft(
			origReplyTo.topicRootId,
			origReplyTo.monoforumPeerId);
	}

	if (check.decision == RelayDecision::Ready) {
		AppendLog(TrKey::LogSendText);
		SendTextViaAlt(
			check.altUserId,
			check.discId,
			cleanedText,
			origReplyTo,
			origOptions,
			webPage);
		return true;
	}

	AppendLog(TrKey::LogSendTextAsync);
	ResolveAltChannel(
		check.altUserId,
		check.discId,
		check.origin,
		[=](bool ok, const QString &code) {
			if (!ok) {
				Ui::Toast::Show(FormatError(code));
				return;
			}
			SendTextViaAlt(
				check.altUserId,
				check.discId,
				cleanedText,
				origReplyTo,
				origOptions,
				webPage);
		});
	return true;
}

bool TryRelayExistingDocument(
		Api::MessageToSend &message,
		not_null<DocumentData*> document) {
	const auto history = message.action.history;
	const auto check = CheckRelayTarget(history, message.action.replyTo.topicRootId);
	if (check.decision == RelayDecision::PassThrough) {
		return false;
	}
	if (message.action.options.scheduled) {
		Ui::Toast::Show(RelayTr(TrKey::ErrScheduledUnsupported));
		return true;
	}
	if (message.action.options.price || message.action.options.starsApproved) {
		Ui::Toast::Show(RelayTr(TrKey::ErrPaidUnsupported));
		return true;
	}
	if (check.decision == RelayDecision::Blocked) {
		Ui::Toast::Show(check.errorToast);
		return true;
	}

	const auto docId = document->id;
	const auto fallbackInputDoc = document->mtpInput();
	const auto isSticker = (document->sticker() != nullptr);
	const auto stickerSet = isSticker ? document->sticker()->set : StickerSetIdentifier();
	const auto mediaSpoiler = message.action.options.mediaSpoiler;
	const auto cleanedCaption = StripMentionNameTags(message.textWithTags);
	const auto origReplyTo = message.action.replyTo;
	const auto origOptions = message.action.options;

	if (message.action.clearDraft) {
		history->clearCloudDraft(
			origReplyTo.topicRootId,
			origReplyTo.monoforumPeerId);
	}

	AppendLog(isSticker ? TrKey::LogSendSticker : TrKey::LogSendMedia);
	if (check.decision == RelayDecision::Ready) {
		SendDocumentViaAlt(
			check.altUserId,
			check.discId,
			docId,
			fallbackInputDoc,
			stickerSet,
			isSticker,
			mediaSpoiler,
			cleanedCaption,
			origReplyTo,
			origOptions);
		return true;
	}

	ResolveAltChannel(
		check.altUserId,
		check.discId,
		check.origin,
		[=](bool ok, const QString &code) {
			if (!ok) {
				Ui::Toast::Show(FormatError(code));
				return;
			}
			SendDocumentViaAlt(
				check.altUserId,
				check.discId,
				docId,
				fallbackInputDoc,
				stickerSet,
				isSticker,
				mediaSpoiler,
				cleanedCaption,
				origReplyTo,
				origOptions);
		});
	return true;
}

bool TryRelayExistingPhoto(
		Api::MessageToSend &message,
		not_null<PhotoData*> photo) {
	const auto history = message.action.history;
	const auto check = CheckRelayTarget(history, message.action.replyTo.topicRootId);
	if (check.decision == RelayDecision::PassThrough) {
		return false;
	}
	if (message.action.options.scheduled) {
		Ui::Toast::Show(RelayTr(TrKey::ErrScheduledUnsupported));
		return true;
	}
	if (check.decision == RelayDecision::Blocked) {
		Ui::Toast::Show(check.errorToast);
		return true;
	}

	const auto inputMedia = MTP_inputMediaPhoto(
		MTP_flags(0),
		photo->mtpInput(),
		MTPint(),
		MTPInputDocument());
	const auto cleanedCaption = StripMentionNameTags(message.textWithTags);
	const auto origReplyTo = message.action.replyTo;
	const auto origOptions = message.action.options;
	if (message.action.clearDraft) {
		history->clearCloudDraft(
			origReplyTo.topicRootId,
			origReplyTo.monoforumPeerId);
	}

	AppendLog(TrKey::LogSendMedia);
	if (check.decision == RelayDecision::Ready) {
		SendRawMediaViaAlt(
			check.altUserId,
			check.discId,
			inputMedia,
			cleanedCaption,
			origReplyTo,
			origOptions,
			TrKey::ErrMediaFailed);
		return true;
	}

	ResolveAltChannel(
		check.altUserId,
		check.discId,
		check.origin,
		[=](bool ok, const QString &code) {
			if (!ok) {
				Ui::Toast::Show(FormatError(code));
				return;
			}
			SendRawMediaViaAlt(
				check.altUserId,
				check.discId,
				inputMedia,
				cleanedCaption,
				origReplyTo,
				origOptions,
				TrKey::ErrMediaFailed);
		});
	return true;
}

bool TryRelayFiles(
		Ui::PreparedList &list,
		SendMediaType type,
		std::shared_ptr<SendingAlbum> album,
		Api::SendAction &action) {
	const auto history = action.history;
	const auto check = CheckRelayTarget(history, action.replyTo.topicRootId);
	if (check.decision == RelayDecision::PassThrough) {
		return false;
	}
	if (action.options.scheduled) {
		Ui::Toast::Show(RelayTr(TrKey::ErrScheduledUnsupported));
		return true;
	}
	if (action.options.price || action.options.starsApproved) {
		Ui::Toast::Show(RelayTr(TrKey::ErrPaidUnsupported));
		return true;
	}
	if (check.decision == RelayDecision::Blocked) {
		Ui::Toast::Show(check.errorToast);
		return true;
	}

	for (auto &file : list.files) {
		file.caption = StripMentionNameTags(file.caption);
	}
	const auto origReplyTo = action.replyTo;
	const auto origOptions = action.options;
	const auto hasAlbum = (album != nullptr);
	if (action.clearDraft) {
		history->clearCloudDraft(
			origReplyTo.topicRootId,
			origReplyTo.monoforumPeerId);
	}

	AppendLog(TrKey::LogSendMedia);
	const auto dispatch = [=](Ui::PreparedList &&movedList) {
		const auto altSession = FindSession(check.altUserId);
		const auto altChannel = altSession ? altSession->data().channelLoaded(check.discId) : nullptr;
		if (!altSession || !altChannel) {
			Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
			return;
		}
		auto altAction = BuildAltAction(altSession, altChannel, origReplyTo, origOptions);
		auto altAlbum = hasAlbum ? std::make_shared<SendingAlbum>() : nullptr;
		altSession->api().sendFiles(
			std::move(movedList),
			type,
			std::move(altAlbum),
			altAction);
	};

	if (check.decision == RelayDecision::Ready) {
		dispatch(std::move(list));
		return true;
	}

	const auto sharedList = std::make_shared<Ui::PreparedList>(std::move(list));
	ResolveAltChannel(
		check.altUserId,
		check.discId,
		check.origin,
		[=](bool ok, const QString &code) {
			if (!ok) {
				Ui::Toast::Show(FormatError(code));
				return;
			}
			dispatch(std::move(*sharedList));
		});
	return true;
}

bool TryRelayFile(
		const QByteArray &fileContent,
		SendMediaType type,
		const Api::SendAction &action) {
	const auto history = action.history;
	const auto check = CheckRelayTarget(history, action.replyTo.topicRootId);
	if (check.decision == RelayDecision::PassThrough) {
		return false;
	}
	if (action.options.scheduled) {
		Ui::Toast::Show(RelayTr(TrKey::ErrScheduledUnsupported));
		return true;
	}
	if (check.decision == RelayDecision::Blocked) {
		Ui::Toast::Show(check.errorToast);
		return true;
	}

	const auto origReplyTo = action.replyTo;
	const auto origOptions = action.options;
	if (action.clearDraft) {
		history->clearCloudDraft(
			origReplyTo.topicRootId,
			origReplyTo.monoforumPeerId);
	}

	AppendLog(TrKey::LogSendMedia);
	const auto dispatch = [=] {
		const auto altSession = FindSession(check.altUserId);
		const auto altChannel = altSession ? altSession->data().channelLoaded(check.discId) : nullptr;
		if (!altSession || !altChannel) {
			Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
			return;
		}
		altSession->api().sendFile(
			fileContent,
			type,
			BuildAltAction(altSession, altChannel, origReplyTo, origOptions));
	};

	if (check.decision == RelayDecision::Ready) {
		dispatch();
		return true;
	}

	ResolveAltChannel(
		check.altUserId,
		check.discId,
		check.origin,
		[=](bool ok, const QString &code) {
			if (!ok) {
				Ui::Toast::Show(FormatError(code));
				return;
			}
			dispatch();
		});
	return true;
}

bool TryRelayVoiceMessage(
		QByteArray result,
		VoiceWaveform waveform,
		crl::time duration,
		bool video,
		std::shared_ptr<Media::Encode::VideoSource> videoSource,
		const Api::SendAction &action) {
	const auto history = action.history;
	const auto check = CheckRelayTarget(history, action.replyTo.topicRootId);
	if (check.decision == RelayDecision::PassThrough) {
		return false;
	}
	if (action.options.scheduled) {
		Ui::Toast::Show(RelayTr(TrKey::ErrScheduledUnsupported));
		return true;
	}
	if (action.options.price || action.options.starsApproved) {
		Ui::Toast::Show(RelayTr(TrKey::ErrPaidUnsupported));
		return true;
	}
	if (check.decision == RelayDecision::Blocked) {
		Ui::Toast::Show(check.errorToast);
		return true;
	}

	const auto origReplyTo = action.replyTo;
	const auto origOptions = action.options;
	if (action.clearDraft) {
		history->clearCloudDraft(
			origReplyTo.topicRootId,
			origReplyTo.monoforumPeerId);
	}

	AppendLog(TrKey::LogSendMedia);
	const auto dispatch = [=] {
		const auto altSession = FindSession(check.altUserId);
		const auto altChannel = altSession ? altSession->data().channelLoaded(check.discId) : nullptr;
		if (!altSession || !altChannel) {
			Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
			return;
		}
		altSession->api().sendVoiceMessage(
			result,
			waveform,
			duration,
			video,
			videoSource,
			BuildAltAction(altSession, altChannel, origReplyTo, origOptions));
	};

	if (check.decision == RelayDecision::Ready) {
		dispatch();
		return true;
	}

	ResolveAltChannel(
		check.altUserId,
		check.discId,
		check.origin,
		[=](bool ok, const QString &code) {
			if (!ok) {
				Ui::Toast::Show(FormatError(code));
				return;
			}
			dispatch();
		});
	return true;
}

bool TryBlockDirectMedia(not_null<HistoryItem*> item) {
	const auto check = CheckRelayTarget(item->history(), item->topicRootId());
	if (check.decision == RelayDecision::PassThrough) {
		return false;
	}
	Ui::Toast::Show(check.decision == RelayDecision::Blocked
		? check.errorToast
		: RelayTr(TrKey::ErrDirectMediaBlocked));
	AppendLog(TrKey::LogBlocked, { u"direct_media"_q });
	return true;
}

bool TryBlockDirectPreparedMessage(
		not_null<History*> history,
		MsgId topicRootId,
		uint64 randomId) {
	const auto check = CheckRelayTarget(history, topicRootId);
	if (check.decision == RelayDecision::PassThrough) {
		return false;
	}
	if (randomId != 0) {
		auto &owner = history->owner();
		if (const auto fullId = owner.messageIdByRandomId(randomId)) {
			owner.unregisterMessageRandomId(randomId);
			if (const auto item = owner.message(fullId)) {
				item->destroy();
			}
		}
	}
	Ui::Toast::Show(check.decision == RelayDecision::Blocked
		? check.errorToast
		: RelayTr(TrKey::ErrDirectMediaBlocked));
	AppendLog(TrKey::LogBlocked, { u"direct_prepared"_q });
	return true;
}

bool ShouldSuppressTyping(
		not_null<History*> history,
		MsgId topMsgId) {
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || !cfg.altUserId || cfg.mainUserId == cfg.altUserId) {
		return false;
	}
	if (history->session().userId().bare != cfg.mainUserId) {
		return false;
	}
	const auto channel = history->peer->asChannel();
	if (!IsTargetChannel(channel, topMsgId)) {
		return false;
	}
	return !IsMainBypassed(channel);
}

bool TryRelayReaction(
		not_null<HistoryItem*> item,
		bool addToRecent) {
	const auto check = CheckRelayTarget(item->history(), item->topicRootId(), false);
	if (check.decision == RelayDecision::PassThrough) {
		return false;
	}
	if (check.decision == RelayDecision::Blocked) {
		Ui::Toast::Show(check.errorToast);
		return true;
	}

	const auto msgId = item->id;
	const auto chosen = item->chosenReactions();
	{
		std::vector<StoredReaction> stored;
		for (const auto &r : chosen) {
			if (!r.paid()) {
				stored.push_back(ToStoredReaction(r));
			}
		}
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		LoadReactionsLocked(st);
		const auto key = std::make_pair(check.discId.bare, msgId.bare);
		st.pendingReactionUntilMs[key] = QDateTime::currentMSecsSinceEpoch() + 5000;
		if (stored.empty()) {
			st.altReactions.erase(key);
		} else {
			st.altReactions[key] = std::move(stored);
		}
		SaveReactionsLocked(st);
	}

	AppendLog(TrKey::LogSendReaction);
	if (check.decision == RelayDecision::Ready) {
		SendReactionViaAlt(check.altUserId, check.discId, msgId, chosen, addToRecent);
		return true;
	}

	ResolveAltChannel(
		check.altUserId,
		check.discId,
		check.origin,
		[=](bool ok, const QString &code) {
			if (!ok) {
				Ui::Toast::Show(FormatError(code));
				return;
			}
			SendReactionViaAlt(check.altUserId, check.discId, msgId, chosen, addToRecent);
		});
	return true;
}

bool TryRelayEditMessage(
		not_null<HistoryItem*> item,
		const TextWithEntities &textWithEntities,
		const Data::WebPageDraft &webpage,
		Api::SendOptions options,
		Fn<void()> done,
		Fn<void(const QString &)> fail) {
	const auto channel = item->history()->peer->asChannel();
	if (!channel) {
		return false;
	}
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || item->history()->session().userId().bare != cfg.mainUserId) {
		return false;
	}
	const auto discId = peerToChannel(channel->id);
	const auto key = std::make_pair(discId.bare, item->id.bare);
	uint64 ownerAltUid = 0;
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		if (const auto it = st.msgAltOwner.find(key); it != st.msgAltOwner.end()) {
			ownerAltUid = it->second;
		}
	}
	if (!ownerAltUid) {
		return false;
	}

	const auto altSession = FindSession(ownerAltUid);
	if (!altSession) {
		Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
		if (fail) {
			fail(u"SESSION_OFFLINE"_q);
		}
		return true;
	}

	const auto msgId = item->id;
	const auto hasMedia = (item->media() != nullptr);
	AppendLog(TrKey::LogEditMessage);

	const auto altChannel = altSession->data().channelLoaded(discId);
	if (CheckAltChannel(altChannel, false) == AltChatState::Ok) {
		EditMessageViaAlt(
			ownerAltUid,
			discId,
			msgId,
			textWithEntities,
			webpage,
			options,
			hasMedia,
			std::move(done),
			std::move(fail));
		return true;
	}

	const auto origin = ExtractOrigin(channel, item->topicRootId());
	ResolveAltChannel(
		ownerAltUid,
		discId,
		origin,
		[=](bool ok, const QString &code) {
			if (!ok) {
				Ui::Toast::Show(FormatError(code));
				if (fail) {
					fail(code);
				}
				return;
			}
			EditMessageViaAlt(
				ownerAltUid,
				discId,
				msgId,
				textWithEntities,
				webpage,
				options,
				hasMedia,
				done,
				fail);
		});
	return true;
}

bool TryRelayDeleteMessages(
		not_null<History*> history,
		QVector<MTPint> &ids) {
	const auto channel = history->peer->asChannel();
	if (!channel || ids.isEmpty()) {
		return false;
	}
	const auto cfg = GetConfig();
	if (!cfg.enabled || !cfg.mainUserId || history->session().userId().bare != cfg.mainUserId) {
		return false;
	}
	const auto discId = peerToChannel(channel->id);
	std::map<uint64, QVector<MTPint>> byAlt;
	QVector<MTPint> remaining;
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		for (const auto &mtpId : ids) {
			const auto key = std::make_pair(discId.bare, int64(mtpId.v));
			if (const auto it = st.msgAltOwner.find(key); it != st.msgAltOwner.end()) {
				byAlt[it->second].push_back(mtpId);
			} else {
				remaining.push_back(mtpId);
			}
		}
	}
	if (byAlt.empty()) {
		return false;
	}
	const auto origin = ExtractOrigin(channel, MsgId(0));
	for (const auto &[altUid, list] : byAlt) {
		AppendLog(TrKey::LogDeleteMessage);
		const auto altSession = FindSession(altUid);
		if (!altSession) {
			Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
			continue;
		}
		if (CheckAltChannel(altSession->data().channelLoaded(discId), false) == AltChatState::Ok) {
			DeleteMessagesViaAlt(altUid, discId, list);
		} else {
			ResolveAltChannel(
				altUid,
				discId,
				origin,
				[=](bool ok, const QString &code) {
					if (!ok) {
						Ui::Toast::Show(FormatError(code));
						return;
					}
					DeleteMessagesViaAlt(altUid, discId, list);
				});
		}
	}
	ids = std::move(remaining);
	return ids.isEmpty();
}

bool TryRelayForwardMessages(
		Data::ResolvedForwardDraft &draft,
		Api::SendAction &action,
		FnMut<void()> &successCallback,
		Fn<void(const MessageIdsList&)> &sentCallback) {
	if (draft.items.empty()) {
		return false;
	}
	const auto history = action.history;
	const auto check = CheckRelayTarget(history, action.replyTo.topicRootId);
	if (check.decision == RelayDecision::PassThrough) {
		return false;
	}
	const auto notifyDone = [&] {
		if (successCallback) {
			successCallback();
		}
		if (sentCallback) {
			sentCallback({});
		}
	};
	if (action.options.scheduled) {
		Ui::Toast::Show(RelayTr(TrKey::ErrScheduledUnsupported));
		notifyDone();
		return true;
	}
	if (check.decision == RelayDecision::Blocked) {
		Ui::Toast::Show(check.errorToast);
		notifyDone();
		return true;
	}

	const auto cfg = GetConfig();
	const auto srcHistory = draft.items.front()->history();
	const auto srcPeer = srcHistory->peer;
	const auto srcPeerId = srcPeer->id;
	QVector<MTPint> msgIds;
	msgIds.reserve(int(draft.items.size()));
	for (const auto &item : draft.items) {
		if (item->history()->peer == srcPeer && item->isRegular()) {
			msgIds.push_back(MTP_int(item->id));
		}
	}
	if (msgIds.isEmpty()) {
		notifyDone();
		return true;
	}

	const auto topicRootId = action.replyTo.topicRootId;
	const auto dropAuthor = (draft.options != Data::ForwardOptions::PreserveInfo);
	const auto dropCaptions = (draft.options == Data::ForwardOptions::NoNamesAndCaptions);
	const auto silent = action.options.sendSilent();

	const auto altSession = FindSession(check.altUserId);
	if (!altSession) {
		Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
		notifyDone();
		return true;
	}

	const auto srcChannel = srcPeer->asChannel();
	const auto srcUsername = PublicUsername(srcChannel);
	const auto altSrcCh = srcChannel
		? altSession->data().channelLoaded(peerToChannel(srcChannel->id))
		: nullptr;
	const auto altHasSrc = altSrcCh
		&& CheckAltChannel(altSrcCh, false) == AltChatState::Ok
		&& (!srcUsername.isEmpty() || altSrcCh->amIn());
	const auto isPublicSource = altHasSrc || !srcUsername.isEmpty();

	if (isPublicSource) {
		AppendLog(TrKey::LogForwardPublic);
		const auto runPublicForward = [=] {
			const auto liveAlt = FindSession(check.altUserId);
			if (!liveAlt) {
				Ui::Toast::Show(RelayTr(TrKey::ErrNoAltSession));
				return;
			}
			const auto srcChId = peerToChannel(srcPeerId);
			if (CheckAltChannel(liveAlt->data().channelLoaded(srcChId), false) == AltChatState::Ok) {
				ForwardViaAlt(
					check.altUserId,
					check.discId,
					srcPeerId,
					msgIds,
					topicRootId,
					dropAuthor,
					dropCaptions,
					silent);
				return;
			}
			liveAlt->api().request(MTPcontacts_ResolveUsername(
				MTP_flags(0),
				MTP_string(srcUsername),
				MTP_string()
			)).done([=](const MTPcontacts_ResolvedPeer &res) {
				const auto s = FindSession(check.altUserId);
				if (!s) {
					return;
				}
				res.match([&](const MTPDcontacts_resolvedPeer &d) {
					s->data().processUsers(d.vusers());
					s->data().processChats(d.vchats());
				});
				ForwardViaAlt(
					check.altUserId,
					check.discId,
					srcPeerId,
					msgIds,
					topicRootId,
					dropAuthor,
					dropCaptions,
					silent);
			}).fail([=](const MTP::Error &err) {
				Ui::Toast::Show(RelayTr(TrKey::ErrForwardFailed).arg(err.type()));
			}).send();
		};

		if (check.decision == RelayDecision::Ready) {
			runPublicForward();
		} else {
			ResolveAltChannel(
				check.altUserId,
				check.discId,
				check.origin,
				[=](bool ok, const QString &code) {
					if (!ok) {
						Ui::Toast::Show(FormatError(code));
						return;
					}
					runPublicForward();
				});
		}
		notifyDone();
		return true;
	}

	// Private source forward path.
	if (!cfg.privateForward) {
		Ui::Toast::Show(RelayTr(TrKey::ErrForwardPrivateDisabled));
		AppendLog(TrKey::LogBlocked, { u"private_forward_off"_q });
		notifyDone();
		return true;
	}

	const auto mainSession = FindSession(check.mainUserId);
	const auto altUserInMain = mainSession
		? mainSession->data().userLoaded(UserId(check.altUserId))
		: nullptr;
	const auto mainUserInAlt = altSession->data().userLoaded(UserId(check.mainUserId));
	if (!mainSession || !altUserInMain || !mainUserInAlt || !altUserInMain->accessHash() || !mainUserInAlt->accessHash()) {
		Ui::Toast::Show(RelayTr(TrKey::ErrForwardNoDmPeer));
		AppendLog(TrKey::LogBlocked, { u"no_dm_peer"_q });
		notifyDone();
		return true;
	}

	AppendLog(TrKey::LogForwardPrivate);
	bool leaksMainAuthor = false;
	const auto mainPeerId = peerFromUser(UserId(check.mainUserId));
	for (const auto &item : draft.items) {
		if (!item->Has<HistoryMessageForwarded>()
			&& (srcPeer->isSelf() || item->out() || item->from()->id == mainPeerId)) {
			leaksMainAuthor = true;
			break;
		}
	}
	const auto effectiveKeepHeader = cfg.privateForwardKeepHeader && !leaksMainAuthor;
	const auto mainUserId = check.mainUserId;
	const auto altUserId = check.altUserId;
	const auto discId = check.discId;
	const auto origin = check.origin;
	const auto expectedCount = msgIds.size();
	const auto altPeerId = peerFromUser(UserId(altUserId));

	const auto startDmRelay = [=] {
		const auto liveAltPre = FindSession(altUserId);
		const auto liveMainInAltPre = liveAltPre
			? liveAltPre->data().userLoaded(UserId(mainUserId))
			: nullptr;
		if (!liveAltPre || !liveMainInAltPre) {
			Ui::Toast::Show(RelayTr(TrKey::ErrForwardNoDmPeer));
			return;
		}
		// Step 1: Record current max DM message id in alt's DM with main before forwarding.
		liveAltPre->api().request(MTPmessages_GetHistory(
			liveMainInAltPre->input(),
			MTP_int(0),
			MTP_int(0),
			MTP_int(0),
			MTP_int(1),
			MTP_int(0),
			MTP_int(0),
			MTP_long(0)
		)).done([=](const MTPmessages_Messages &preRes) {
			int32 beforeMaxId = 0;
			const auto scanMax = [&](const QVector<MTPMessage> &msgs) {
				for (const auto &raw : msgs) {
					raw.match([&](const MTPDmessage &d) {
						beforeMaxId = std::max(beforeMaxId, d.vid().v);
					}, [&](const MTPDmessageService &d) {
						beforeMaxId = std::max(beforeMaxId, d.vid().v);
					}, [](const MTPDmessageEmpty &) {});
				}
			};
			preRes.match([&](const MTPDmessages_messages &d) {
				scanMax(d.vmessages().v);
			}, [&](const MTPDmessages_messagesSlice &d) {
				scanMax(d.vmessages().v);
			}, [&](const MTPDmessages_channelMessages &d) {
				scanMax(d.vmessages().v);
			}, [](const MTPDmessages_messagesNotModified &) {});

			const auto liveMain = FindSession(mainUserId);
			const auto liveSrcPeer = liveMain ? liveMain->data().peerLoaded(srcPeerId) : nullptr;
			const auto liveAltUser = liveMain ? liveMain->data().userLoaded(UserId(altUserId)) : nullptr;
			if (!liveMain || !liveSrcPeer || !liveAltUser) {
				Ui::Toast::Show(RelayTr(TrKey::ErrForwardNoDmPeer));
				return;
			}
			QVector<MTPlong> randomIds;
			base::flat_set<uint64> sentRandomSet;
			randomIds.reserve(msgIds.size());
			for (int i = 0; i < msgIds.size(); ++i) {
				const auto rid = base::RandomValue<uint64>();
				randomIds.push_back(MTP_long(rid));
				sentRandomSet.emplace(rid);
			}
			using Flag = MTPmessages_ForwardMessages::Flag;
			auto dmFlags = MTPmessages_ForwardMessages::Flags(Flag::f_silent);
			if (!effectiveKeepHeader || dropAuthor) {
				dmFlags |= Flag::f_drop_author;
			}
			if (dropCaptions) {
				dmFlags |= Flag::f_drop_media_captions;
			}
			// Step 2: Main forwards private source messages to alt DM.
			liveMain->api().request(MTPmessages_ForwardMessages(
				MTP_flags(dmFlags),
				liveSrcPeer->input(),
				MTP_vector<MTPint>(msgIds),
				MTP_vector<MTPlong>(randomIds),
				liveAltUser->input(),
				MTPint(), // top_msg_id
				MTPInputReplyTo(),
				MTPint(),
				MTPint(),
				MTP_inputPeerEmpty(),
				MTPInputQuickReplyShortcut(),
				MTPlong(),
				MTPint(),
				MTPlong(),
				MTPSuggestedPost()
			)).done([=](const MTPUpdates &result) {
				const auto liveMainForDelay = FindSession(mainUserId);
				if (liveMainForDelay) {
					liveMainForDelay->api().applyUpdates(result);
				}
				const auto mainDmIds = ExtractSentMsgIds(result, sentRandomSet, altPeerId);

				// Step 3: Poll alt DM for incoming messages with id > beforeMaxId (up to 3 attempts).
				PollAltDmAndForward(
					mainUserId,
					altUserId,
					discId,
					topicRootId,
					beforeMaxId,
					expectedCount,
					mainDmIds,
					!effectiveKeepHeader || dropAuthor,
					dropCaptions,
					silent,
					0);
			}).fail([=](const MTP::Error &err) {
				Ui::Toast::Show(RelayTr(TrKey::ErrForwardFailed).arg(err.type()));
			}).send();
		}).fail([=](const MTP::Error &err) {
			Ui::Toast::Show(RelayTr(TrKey::ErrForwardFailed).arg(err.type()));
		}).send();
	};

	if (check.decision == RelayDecision::Ready) {
		startDmRelay();
	} else {
		ResolveAltChannel(
			altUserId,
			discId,
			origin,
			[=](bool ok, const QString &code) {
				if (!ok) {
					Ui::Toast::Show(FormatError(code));
					return;
				}
				startDmRelay();
			});
	}
	notifyDone();
	return true;
}

QString ReadSimpleLogs(int limit) {
	{
		auto &st = GetState();
		std::lock_guard<std::mutex> lock(st.mutex);
		if (!st.memLogs.empty()) {
			QStringList out;
			int count = 0;
			for (auto it = st.memLogs.rbegin(); it != st.memLogs.rend() && count < limit; ++it, ++count) {
				out.push_back(FormatLogEntry(*it));
			}
			return out.join(u"\n"_q);
		}
	}
	QFile f(LogPath());
	if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
		return RelayTr(TrKey::LogsEmpty);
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
		return RelayTr(TrKey::LogsEmpty);
	}
	QStringList out;
	for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
		out.push_back(*it);
	}
	return out.join(u"\n"_q);
}

} // namespace CommentRelay
