#pragma once

#include "api/api_common.h"
#include "data/data_msg_id.h"
#include "data/data_peer_id.h"
#include "history/history_item.h"

#include <QString>
#include <QVector>

class ChannelData;
class History;

namespace CommentRelay {

struct Config {
	bool enabled = true;
	uint64 mainUserId = 0;
	uint64 altUserId = 0;
	bool autoComments = true;
	bool skipAdminGroups = true;
	QVector<uint64> groups;
	QVector<uint64> excludeGroups;
};

[[nodiscard]] Config GetConfig();
void SetConfig(const Config &cfg);
[[nodiscard]] rpl::producer<> ConfigUpdates();

[[nodiscard]] bool IsActive();
[[nodiscard]] bool IsTargetChannel(ChannelData *channel, MsgId topicRootId = 0);

// Inbound rewrite (called from HistoryItem constructor).
[[nodiscard]] MessageFlags RewriteFlags(
	not_null<History*> history,
	PeerId rawFrom,
	MessageFlags flags);
[[nodiscard]] PeerId RewriteFrom(
	not_null<History*> history,
	PeerId rawFrom);

// Outbound text/reply relay (called from ApiWrap::sendMessage).
// Returns true if the message was intercepted (handled or refused with toast).
[[nodiscard]] bool TryRelayMessage(Api::MessageToSend &message);

// Simplified log viewer (last `limit` lines, no message text or usernames).
[[nodiscard]] QString ReadSimpleLogs(int limit = 30);

} // namespace CommentRelay
