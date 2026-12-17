#pragma once

#include "api/api_common.h"
#include "base/flat_map.h"
#include "data/data_msg_id.h"
#include "data/data_peer_id.h"
#include "history/history_item.h"

#include <QByteArray>
#include <QString>
#include <QVector>

#include <memory>
#include <vector>

class ChannelData;
class DocumentData;
class History;
class HistoryItem;
class PeerData;
class PhotoData;
struct SendingAlbum;
enum class SendMediaType;

namespace Data {
struct MessageReaction;
struct ReactionId;
struct RecentReaction;
struct ResolvedForwardDraft;
struct WebPageDraft;
} // namespace Data

namespace Main {
struct SendAsPeer;
class Session;
} // namespace Main

namespace Media::Encode {
struct VideoSource;
} // namespace Media::Encode

namespace Ui {
struct PreparedList;
} // namespace Ui

using VoiceWaveform = QVector<signed char>;

namespace CommentRelay {

enum class TrKey {
	// Section & Headers
	SectionTitle,
	HeaderAccountAssignment,
	HeaderRelay,
	HeaderPrivateForward,
	HeaderLogs,

	// Settings rows & descriptions
	MainAccount,
	SubAccount,
	Blacklist,
	MasterSwitch,
	SkipAdminGroups,
	SkipAdminGroupsDesc,
	PrivateForwardSwitch,
	PrivateForwardKeepHeader,
	LogsButton,

	// Account / Blacklist picker
	Unselected,
	UnselectedDisabled,
	AccountNotLoggedIn,
	BlacklistEmpty,
	BlacklistCount,
	BlacklistDesc,
	SaveButton,
	CancelButton,
	CloseButton,

	// SendAs switch toasts
	SwitchedSub,
	SwitchedMain,
	SwitchedChannel,

	// Join confirm dialog
	JoinConfirmText,
	JoinConfirmButton,

	// Errors & Toasts
	ErrNoAltSession,
	ErrAltNotJoined,
	ErrAltBanned,
	ErrJoinRequest,
	ErrForumUnsupported,
	ErrChannelPrivate,
	ErrNotFoundOrClosed,
	ErrFloodWait,
	ErrSlowmodeWait,
	ErrScheduledUnsupported,
	ErrPaidUnsupported,
	ErrSendFailed,
	ErrStickerFailed,
	ErrMediaFailed,
	ErrReactionFailed,
	ErrEditFailed,
	ErrDeleteFailed,
	ErrForwardPrivateDisabled,
	ErrForwardNoDmPeer,
	ErrForwardFailed,
	ErrDirectMediaBlocked,

	// Logs
	LogsEmpty,
	LogResolveOk,
	LogResolveFail,
	LogSendText,
	LogSendTextAsync,
	LogSendSticker,
	LogSendMedia,
	LogSendReaction,
	LogEditMessage,
	LogDeleteMessage,
	LogForwardPublic,
	LogForwardPrivate,
	LogBlocked,
	LogSwitchedSub,
	LogSwitchedMain,
};

[[nodiscard]] bool IsChinese();
[[nodiscard]] QString RelayTr(TrKey key);
[[nodiscard]] rpl::producer<QString> RelayTrRpl(TrKey key);

struct Config {
	bool enabled = true;
	uint64 mainUserId = 0;
	uint64 altUserId = 0;
	bool autoComments = true;
	bool skipAdminGroups = true;
	bool privateForward = false;
	bool privateForwardKeepHeader = false;
	QVector<uint64> blacklist;
	QVector<uint64> groups;
	QVector<uint64> excludeGroups;
};

[[nodiscard]] Config GetConfig();
void SetConfig(const Config &cfg);
[[nodiscard]] rpl::producer<> ConfigUpdates();
[[nodiscard]] rpl::producer<ChannelId> ChatStateUpdates();

[[nodiscard]] bool IsActive();
[[nodiscard]] bool IsTargetChannel(const ChannelData *channel, MsgId topicRootId = 0);
[[nodiscard]] bool IsMainBypassed(const ChannelData *channel);
void ClearChatBypass(ChannelData *channel);

// joinToWrite unlock & main join confirmation.
[[nodiscard]] bool ShouldUnlockJoinToWrite(const ChannelData *channel);
[[nodiscard]] bool ShouldConfirmMainJoin(const ChannelData *channel);
[[nodiscard]] QString MainAccountName();

// SendAs quick-switch integration.
[[nodiscard]] bool ShouldShowSendAs(not_null<PeerData*> peer);
[[nodiscard]] std::vector<Main::SendAsPeer> BuildSendAsList(
	not_null<PeerData*> peer,
	const std::vector<Main::SendAsPeer> &nativeList);
[[nodiscard]] not_null<PeerData*> ResolveSendAsPeer(
	not_null<PeerData*> peer,
	const std::vector<Main::SendAsPeer> &nativeList,
	PeerId nativeChosen);
// Returns true if handled locally (never send sub-account user_id to server).
[[nodiscard]] bool HandleSendAsSelection(
	not_null<PeerData*> peer,
	not_null<PeerData*> chosen);
void NotifyChatStateChanged(ChannelId channelId);

// Inbound virtual-self layer.
[[nodiscard]] MessageFlags RewriteFlags(
	not_null<History*> history,
	MsgId id,
	PeerId rawFrom,
	MessageFlags flags);
[[nodiscard]] PeerId RewriteFrom(
	not_null<History*> history,
	MsgId id,
	PeerId rawFrom);
[[nodiscard]] bool CanEditRelayedItem(not_null<const HistoryItem*> item);
[[nodiscard]] bool ApplyAltReactions(
	not_null<HistoryItem*> item,
	std::vector<Data::MessageReaction> &list,
	base::flat_map<Data::ReactionId, std::vector<Data::RecentReaction>> &recent);

// Outbound relay hooks. Return true if intercepted (handled or blocked with toast).
[[nodiscard]] bool TryRelayMessage(Api::MessageToSend &message);
[[nodiscard]] bool TryRelayExistingDocument(
	Api::MessageToSend &message,
	not_null<DocumentData*> document);
[[nodiscard]] bool TryRelayExistingPhoto(
	Api::MessageToSend &message,
	not_null<PhotoData*> photo);
[[nodiscard]] bool TryRelayFiles(
	Ui::PreparedList &list,
	SendMediaType type,
	std::shared_ptr<SendingAlbum> album,
	Api::SendAction &action);
[[nodiscard]] bool TryRelayFile(
	const QByteArray &fileContent,
	SendMediaType type,
	const Api::SendAction &action);
[[nodiscard]] bool TryRelayVoiceMessage(
	QByteArray result,
	VoiceWaveform waveform,
	crl::time duration,
	bool video,
	std::shared_ptr<Media::Encode::VideoSource> videoSource,
	const Api::SendAction &action);
[[nodiscard]] bool TryBlockDirectMedia(not_null<HistoryItem*> item);
[[nodiscard]] bool TryBlockDirectPreparedMessage(
	not_null<History*> history,
	MsgId topicRootId,
	uint64 randomId);
[[nodiscard]] bool ShouldSuppressTyping(
	not_null<History*> history,
	MsgId topMsgId);
[[nodiscard]] bool TryRelayReaction(
	not_null<HistoryItem*> item,
	bool addToRecent);
[[nodiscard]] bool TryRelayEditMessage(
	not_null<HistoryItem*> item,
	const TextWithEntities &textWithEntities,
	const Data::WebPageDraft &webpage,
	Api::SendOptions options,
	Fn<void()> done,
	Fn<void(const QString &)> fail);
[[nodiscard]] bool TryRelayDeleteMessages(
	not_null<History*> history,
	QVector<MTPint> &ids);
[[nodiscard]] bool TryRelayForwardMessages(
	Data::ResolvedForwardDraft &draft,
	Api::SendAction &action,
	FnMut<void()> &successCallback,
	Fn<void(const MessageIdsList&)> &sentCallback);

// Simplified log viewer (last `limit` lines, localized dynamically, no message text or usernames).
[[nodiscard]] QString ReadSimpleLogs(int limit = 30);

} // namespace CommentRelay
