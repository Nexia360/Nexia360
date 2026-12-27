/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/app/community_tabs.h"

#include <algorithm>
#include <chrono>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/string.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/nexia_party.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/presence_manager.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xam_state.h"

namespace xe {
namespace app {

namespace {

using kernel::GameInvite;
using kernel::NexiaParty;
using kernel::PartyInfo;
using kernel::PartyMember;
using kernel::PartyStatus;
using Clock = std::chrono::steady_clock;

struct Friend {
  uint64_t xuid = 0;
  std::string gamertag;
  std::string presence;
  bool online = false;
};

kernel::xam::UserProfile* LocalProfile() {
  auto* state = kernel::kernel_state();
  return state && state->xam_state()
             ? state->xam_state()->GetUserProfile(static_cast<uint32_t>(0))
             : nullptr;
}

class FriendList {
 public:
  void Update() {
    const auto now = Clock::now();
    if (now < next_read_) {
      return;
    }
    next_read_ = now + std::chrono::seconds(1);
    friends_.clear();
    xuids_.clear();
    in_session_ = false;
    auto* profile = LocalProfile();
    if (!profile) {
      return;
    }
    in_session_ = profile->FindValidInviteSession().has_value();
    auto* presence = kernel::kernel_state()->xam_state()->presence_manager();
    for (const auto& peer :
         presence->GetFriendsPresenceSorted(profile->xuid())) {
      Friend entry;
      entry.xuid = peer.xuid;
      entry.gamertag = peer.Gamertag;
      entry.online = (peer.state & X_ONLINE_FRIENDSTATE_FLAG_ONLINE) != 0;
      if (entry.online) {
        std::u16string text;
        for (size_t i = 0; i < X_MAX_RICHPRESENCE_SIZE; ++i) {
          const char16_t character = peer.wszRichPresence[i];
          if (!character || character == u'\n') {
            break;
          }
          text.push_back(character);
        }
        entry.presence = xe::to_utf8(text);
      }
      xuids_.insert(entry.xuid);
      friends_.push_back(std::move(entry));
    }
  }

  const std::vector<Friend>& friends() const { return friends_; }
  bool Has(uint64_t xuid) const { return xuids_.count(xuid) != 0; }
  bool in_session() const { return in_session_; }

  void LoadPictures(bool online_only) {
    const auto now = Clock::now();
    if (now < next_pictures_) {
      return;
    }
    next_pictures_ = now + std::chrono::seconds(5);
    std::set<uint64_t> wanted;
    for (const Friend& entry : friends_) {
      if ((entry.online || !online_only) &&
          !NexiaParty::Get().Picture(entry.xuid)) {
        wanted.insert(entry.xuid);
      }
    }
    if (!wanted.empty()) {
      NexiaParty::Get().LoadPictures(std::move(wanted));
    }
  }

 private:
  std::vector<Friend> friends_;
  std::set<uint64_t> xuids_;
  bool in_session_ = false;
  Clock::time_point next_read_;
  Clock::time_point next_pictures_;
};

CommunityRow Row(std::string key, std::string label,
                 std::function<void()> action, bool enabled = true) {
  CommunityRow row;
  row.key = std::move(key);
  row.label = std::move(label);
  row.action = std::move(action);
  row.enabled = enabled;
  return row;
}

std::string XuidKey(uint64_t xuid) { return fmt::format("{:016X}", xuid); }

bool InParty(const PartyStatus& status, uint64_t xuid) {
  return std::any_of(
      status.members.begin(), status.members.end(),
      [xuid](const PartyMember& member) { return member.xuid == xuid; });
}

std::string InviteToGame(std::set<uint64_t> xuids) {
  auto* profile = LocalProfile();
  if (!profile) {
    return {};
  }
  const auto session = profile->FindValidInviteSession();
  if (!session.has_value()) {
    return "Start or join a game session first.";
  }
  NexiaParty::Get().InviteToGame(profile->GetOnlineXUID(), std::move(xuids),
                                 session.value()->GetSessionID());
  return {};
}

std::string VoiceText() {
  const std::string voice = NexiaParty::Get().VoiceState();
  if (voice == "on") {
    return "Party Chat";
  }
  return voice == "off" ? "Game Chat" : "No Chat";
}

void ShowMessage(CommunityPage& page, std::string& message) {
  auto& party = NexiaParty::Get();
  std::string latest = party.TakeMessage();
  if (!latest.empty()) {
    message = std::move(latest);
  }
  page.message = party.busy() ? "Please wait..." : message;
}

class PartyTab final : public CommunityTab {
 public:
  Icon icon() const override { return Icon::kParty; }

  std::string title() override {
    const size_t members = NexiaParty::Get().Members().size();
    return members ? fmt::format("Xbox Live Party ({})", members)
                   : std::string("Xbox Live Party");
  }

  std::string count() override {
    return std::to_string(NexiaParty::Get().Members().size());
  }

  void Refresh(CommunityPage& page) override;

 private:
  enum class View { kParty, kInvite, kOptions, kMember };

  void Show(View view) {
    view_ = view;
    message_.clear();
  }

  void BuildFind(CommunityPage& page, const PartyStatus& status);
  void BuildParty(CommunityPage& page, const PartyStatus& status);
  void BuildInvite(CommunityPage& page, const PartyStatus& status);
  void BuildOptions(CommunityPage& page, const PartyStatus& status);
  void BuildMember(CommunityPage& page, const PartyStatus& status);

  FriendList friends_;
  View view_ = View::kParty;
  std::string message_;
  uint64_t member_ = 0;
  std::set<uint64_t> invited_;
  Clock::time_point next_find_;
};

void PartyTab::Refresh(CommunityPage& page) {
  friends_.Update();
  ShowMessage(page, message_);

  const PartyStatus status = NexiaParty::Get().Status();
  if (status.members.empty()) {
    view_ = View::kParty;
    BuildFind(page, status);
    return;
  }

  if (view_ == View::kMember && !InParty(status, member_)) {
    view_ = View::kParty;
  }
  page.view = 1 + static_cast<int>(view_);
  if (view_ != View::kParty) {
    page.back = [this]() { Show(View::kParty); };
  }
  switch (view_) {
    case View::kInvite:
      BuildInvite(page, status);
      break;
    case View::kOptions:
      BuildOptions(page, status);
      break;
    case View::kMember:
      BuildMember(page, status);
      break;
    default:
      BuildParty(page, status);
      break;
  }
}

void PartyTab::BuildFind(CommunityPage& page, const PartyStatus& status) {
  auto& party = NexiaParty::Get();
  if (!status.signed_in) {
    page.rows.push_back(
        Row("signin", "Sign in to Xbox Live to use Party", {}, false));
    return;
  }

  const auto now = Clock::now();
  if (now >= next_find_) {
    next_find_ = now + std::chrono::seconds(5);
    party.Find();
  }

  page.rows.push_back(Row("create", "Start Xbox Live Party", [this]() {
    message_.clear();
    invited_.clear();
    NexiaParty::Get().Create();
  }));

  bool loaded = false;
  std::vector<PartyInfo> parties = party.Parties(&loaded);
  const auto rank = [this](const PartyInfo& info) {
    if (info.invited) {
      return 0;
    }
    return std::any_of(info.members.begin(), info.members.end(),
                       [this](const PartyMember& member) {
                         return friends_.Has(member.xuid);
                       })
               ? 1
               : 2;
  };
  std::stable_sort(parties.begin(), parties.end(),
                   [&rank](const PartyInfo& a, const PartyInfo& b) {
                     return rank(a) < rank(b);
                   });
  for (const PartyInfo& info : parties) {
    CommunityRow row =
        Row(info.id, "Join " + info.name, [this, id = info.id]() {
          message_.clear();
          invited_.clear();
          NexiaParty::Get().Join(id);
        });
    CommunityPlayer player;
    player.xuid = info.owner;
    player.picture = party.Picture(info.owner);
    player.status = friends_.Has(info.owner) ? CommunityPlayer::Status::kFriend
                                             : CommunityPlayer::Status::kPlayer;
    player.detail = fmt::format("{} of {}{}", info.members.size(), info.max,
                                info.invited ? ", you're invited" : "");
    row.player = std::move(player);
    page.rows.push_back(std::move(row));
  }
  if (parties.empty()) {
    page.rows.push_back(Row(
        "none", loaded ? "No parties to join right now" : "Finding parties...",
        {}, false));
  }
}

void PartyTab::BuildParty(CommunityPage& page, const PartyStatus& status) {
  auto& party = NexiaParty::Get();
  page.rows.push_back(Row(
      "invite", "Invite Players to Party", [this]() { Show(View::kInvite); },
      status.members.size() < status.max));
  page.rows.push_back(Row(
      "game", "Invite Party to Game",
      [this]() {
        const auto others = NexiaParty::Get().Others();
        message_ = InviteToGame({others.begin(), others.end()});
      },
      friends_.in_session() && status.members.size() > 1));
  page.rows.push_back(
      Row("options",
          fmt::format("Party Options:  {}{}", VoiceText(),
                      status.invite_only ? ", Invite Only" : ""),
          [this]() { Show(View::kOptions); }));

  std::vector<PartyMember> members = status.members;
  std::stable_partition(members.begin(), members.end(),
                        [&status](const PartyMember& member) {
                          return member.xuid == status.owner;
                        });
  for (const PartyMember& member : members) {
    std::function<void()> open;
    if (member.xuid != status.self) {
      open = [this, xuid = member.xuid]() {
        member_ = xuid;
        Show(View::kMember);
      };
    }
    CommunityRow row =
        Row(XuidKey(member.xuid), member.gamertag, std::move(open));
    CommunityPlayer player;
    player.xuid = member.xuid;
    player.picture = party.Picture(member.xuid);
    player.detail = member.game.empty() ? "Online" : member.game;
    player.owner = member.xuid == status.owner;
    player.status = friends_.Has(member.xuid)
                        ? CommunityPlayer::Status::kFriend
                        : CommunityPlayer::Status::kPlayer;
    if (party.IsMuted(member.xuid)) {
      player.chat = CommunityPlayer::Chat::kMuted;
    } else if (member.talking) {
      player.chat = CommunityPlayer::Chat::kTalking;
    } else if (member.in_voice) {
      player.chat = CommunityPlayer::Chat::kQuiet;
    }
    row.player = std::move(player);
    page.rows.push_back(std::move(row));
  }

  page.x_button = {"Leave Party", [this]() {
                     message_.clear();
                     next_find_ = Clock::now() + std::chrono::seconds(1);
                     NexiaParty::Get().Leave();
                   }};
  const std::string voice = party.VoiceState();
  if (voice == "on" || voice == "off") {
    page.y_button = {"Chat Channel", [this]() {
                       auto& current = NexiaParty::Get();
                       current.SetVoice(!current.voice_on());
                       message_ = current.voice_on() ? "You're in Party Chat."
                                                     : "You're in Game Chat.";
                     }};
  }
}

void PartyTab::BuildInvite(CommunityPage& page, const PartyStatus& status) {
  friends_.LoadPictures(true);
  for (const Friend& entry : friends_.friends()) {
    if (!entry.online || InParty(status, entry.xuid)) {
      continue;
    }
    CommunityRow row =
        Row(XuidKey(entry.xuid), entry.gamertag, [this, xuid = entry.xuid]() {
          message_.clear();
          invited_.insert(xuid);
          NexiaParty::Get().Invite(xuid);
        });
    CommunityPlayer player;
    player.xuid = entry.xuid;
    player.picture = NexiaParty::Get().Picture(entry.xuid);
    player.status = CommunityPlayer::Status::kFriend;
    player.detail = invited_.count(entry.xuid) ? "Invited"
                    : entry.presence.empty()   ? "Online"
                                               : entry.presence;
    row.player = std::move(player);
    page.rows.push_back(std::move(row));
  }
  if (page.rows.empty()) {
    page.rows.push_back(
        Row("none", "None of your friends are online", {}, false));
  }
}

void PartyTab::BuildOptions(CommunityPage& page, const PartyStatus& status) {
  const std::string voice = NexiaParty::Get().VoiceState();
  CommunityRow chat = Row(
      "chat", "Chat Channel",
      []() {
        auto& party = NexiaParty::Get();
        party.SetVoice(!party.voice_on());
      },
      voice == "on" || voice == "off");
  chat.value = voice == "disabled"      ? "Voice chat is off in Settings"
               : voice == "unavailable" ? "Not connected"
                                        : VoiceText();
  page.rows.push_back(std::move(chat));

  const bool invite_only = status.invite_only;
  CommunityRow who = Row(
      "who", "Who Can Join",
      [this, invite_only]() {
        message_.clear();
        NexiaParty::Get().SetInviteOnly(!invite_only);
      },
      status.owner == status.self);
  who.value = invite_only ? "Invite Only" : "Anyone";
  page.rows.push_back(std::move(who));
}

void PartyTab::BuildMember(CommunityPage& page, const PartyStatus& status) {
  const auto member = std::find_if(
      status.members.begin(), status.members.end(),
      [this](const PartyMember& entry) { return entry.xuid == member_; });
  if (member == status.members.end()) {
    return;
  }
  const uint64_t xuid = member->xuid;
  const std::string gamertag = member->gamertag;
  const bool muted = NexiaParty::Get().IsMuted(xuid);
  page.rows.push_back(
      Row("mute", (muted ? "Unmute " : "Mute ") + gamertag,
          [xuid, muted]() { NexiaParty::Get().SetMuted(xuid, !muted); }));
  if (!friends_.Has(xuid)) {
    page.rows.push_back(
        Row("friend", "Send Friend Request", [this, xuid, gamertag]() {
          message_.clear();
          NexiaParty::Get().AddFriend(xuid, gamertag);
        }));
  }
  if (status.owner == status.self) {
    page.rows.push_back(Row("kick", "Kick from Party", [this, xuid]() {
      Show(View::kParty);
      NexiaParty::Get().Kick(xuid);
    }));
    page.rows.push_back(Row("ban", "Ban from Party", [this, xuid]() {
      Show(View::kParty);
      NexiaParty::Get().Ban(xuid);
    }));
  }
}

class FriendsTab final : public CommunityTab {
 public:
  explicit FriendsTab(std::function<void()> manage_friends)
      : manage_friends_(std::move(manage_friends)) {}

  Icon icon() const override { return Icon::kFriends; }
  std::string title() override { return "Friends (" + count() + ")"; }

  std::string count() override {
    friends_.Update();
    const auto& list = friends_.friends();
    return std::to_string(
        std::count_if(list.begin(), list.end(),
                      [](const Friend& entry) { return entry.online; }));
  }

  void Refresh(CommunityPage& page) override {
    friends_.Update();
    friends_.LoadPictures(false);
    ShowMessage(page, message_);
    if (selected_) {
      BuildFriend(page);
      return;
    }

    CommunityRow manage = Row("manage", "Manage Friends", manage_friends_);
    manage.closes = true;
    page.rows.push_back(std::move(manage));
    for (const Friend& entry : friends_.friends()) {
      std::function<void()> open;
      if (entry.online) {
        open = [this, entry]() {
          selected_ = entry.xuid;
          gamertag_ = entry.gamertag;
          message_.clear();
        };
      }
      CommunityRow row =
          Row(XuidKey(entry.xuid), entry.gamertag, std::move(open));
      CommunityPlayer player;
      player.xuid = entry.xuid;
      player.picture = NexiaParty::Get().Picture(entry.xuid);
      player.status = entry.online ? CommunityPlayer::Status::kFriend
                                   : CommunityPlayer::Status::kNone;
      player.detail = !entry.online            ? "Offline"
                      : entry.presence.empty() ? "Online"
                                               : entry.presence;
      row.player = std::move(player);
      page.rows.push_back(std::move(row));
    }
  }

 private:
  void BuildFriend(CommunityPage& page) {
    const uint64_t xuid = selected_;
    page.view = 1;
    page.back = [this]() {
      selected_ = 0;
      message_.clear();
    };
    const PartyStatus status = NexiaParty::Get().Status();
    const bool in_party = !status.members.empty();
    page.rows.push_back(Row(
        "party", fmt::format("Invite {} to Party", gamertag_),
        [this, xuid, in_party]() {
          message_ = "Invited to your party.";
          if (!in_party) {
            NexiaParty::Get().Create();
          }
          NexiaParty::Get().Invite(xuid);
        },
        status.signed_in && !InParty(status, xuid)));
    page.rows.push_back(Row(
        "game", fmt::format("Invite {} to Game", gamertag_),
        [this, xuid]() { message_ = InviteToGame({xuid}); },
        friends_.in_session()));
  }

  std::function<void()> manage_friends_;
  FriendList friends_;
  uint64_t selected_ = 0;
  std::string gamertag_;
  std::string message_;
};

class MessagesTab final : public CommunityTab {
 public:
  MessagesTab(std::function<void()> open_messages,
              std::function<void()> open_voice_messages)
      : open_messages_(std::move(open_messages)),
        open_voice_messages_(std::move(open_voice_messages)) {}

  Icon icon() const override { return Icon::kMessages; }
  std::string title() override { return "Messages (" + count() + ")"; }
  std::string count() override { return std::to_string(Counts().total()); }

  void Refresh(CommunityPage& page) override {
    const kernel::MessageCounts counts = Counts();
    CommunityRow text = Row("text", "Messages", open_messages_);
    text.value = fmt::format("{} new", counts.text);
    text.closes = true;
    page.rows.push_back(std::move(text));
    CommunityRow voice = Row("voice", "Voice Messages", open_voice_messages_);
    voice.value = fmt::format("{} new", counts.voice);
    voice.closes = true;
    page.rows.push_back(std::move(voice));
  }

 private:
  static kernel::MessageCounts Counts() {
    auto* state = kernel::kernel_state();
    auto* live = state ? state->GetXboxLiveAPI() : nullptr;
    return live ? live->message_counts() : kernel::MessageCounts{};
  }

  std::function<void()> open_messages_;
  std::function<void()> open_voice_messages_;
};

class GamesTab final : public CommunityTab {
 public:
  Icon icon() const override { return Icon::kGames; }
  std::string title() override { return "Game Invites (" + count() + ")"; }
  std::string count() override {
    return std::to_string(NexiaParty::Get().GameInvites().size());
  }

  void Refresh(CommunityPage& page) override {
    friends_.Update();
    const std::vector<GameInvite> invites = NexiaParty::Get().GameInvites();
    if (opened_) {
      const auto invite = std::find_if(
          invites.begin(), invites.end(), [this](const GameInvite& entry) {
            return entry.inviter == inviter_ && entry.title_id == title_id_;
          });
      if (invite != invites.end()) {
        BuildInvite(page, *invite);
        return;
      }
      opened_ = false;
    }

    LoadPictures(invites);
    for (const GameInvite& invite : invites) {
      CommunityRow row =
          Row(fmt::format("{:016X}{:08X}", invite.inviter, invite.title_id),
              invite.gamertag, [this, invite]() { Open(invite); });
      CommunityPlayer player;
      player.xuid = invite.inviter;
      player.picture = NexiaParty::Get().Picture(invite.inviter);
      player.status = friends_.Has(invite.inviter)
                          ? CommunityPlayer::Status::kFriend
                          : CommunityPlayer::Status::kPlayer;
      player.detail = GameName(invite);
      row.player = std::move(player);
      page.rows.push_back(std::move(row));
    }
    if (invites.empty()) {
      page.rows.push_back(Row("none", "You have no game invites", {}, false));
    }
  }

 private:
  static std::string GameName(const GameInvite& invite) {
    return invite.game.empty() ? fmt::format("Game {:08X}", invite.title_id)
                               : invite.game;
  }

  static bool IsRunning(uint32_t title_id) {
    auto* state = kernel::kernel_state();
    return state && title_id && state->title_id() == title_id;
  }

  void LoadPictures(const std::vector<GameInvite>& invites) {
    const auto now = Clock::now();
    if (now < next_pictures_) {
      return;
    }
    next_pictures_ = now + std::chrono::seconds(5);
    std::set<uint64_t> wanted;
    for (const GameInvite& invite : invites) {
      if (!NexiaParty::Get().Picture(invite.inviter)) {
        wanted.insert(invite.inviter);
      }
    }
    if (!wanted.empty()) {
      NexiaParty::Get().LoadPictures(std::move(wanted));
    }
  }

  void Open(const GameInvite& invite) {
    opened_ = true;
    inviter_ = invite.inviter;
    title_id_ = invite.title_id;
    can_join_ = IsRunning(invite.title_id);
    reason_.clear();
    if (!can_join_) {
      const auto target = kernel::xam::FindHubJoinTarget(
          invite.title_id, invite.update, invite.update_hash);
      can_join_ = target.ok;
      reason_ = target.reason;
    }
  }

  void BuildInvite(CommunityPage& page, const GameInvite& invite) {
    page.view = 1;
    page.back = [this]() { opened_ = false; };
    page.message = reason_;

    CommunityRow join = Row(
        "join", "Join " + GameName(invite), [invite]() { Join(invite); },
        can_join_);
    join.closes = true;
    page.rows.push_back(std::move(join));
    page.rows.push_back(Row("decline", "Decline Invite", [this, invite]() {
      opened_ = false;
      NexiaParty::Get().RemoveGameInvite(invite.inviter, invite.title_id);
    }));
  }

  static void Join(const GameInvite& invite) {
    NexiaParty::Get().RemoveGameInvite(invite.inviter, invite.title_id);
    if (!IsRunning(invite.title_id)) {
      kernel::xam::StartHubJoin(invite.inviter, invite.title_id, invite.update,
                                invite.update_hash);
      return;
    }
    auto* profile = LocalProfile();
    if (!profile) {
      return;
    }
    kernel::X_INVITE_INFO accepted = {};
    accepted.xuid_invitee = profile->GetOnlineXUID();
    accepted.xuid_inviter = invite.inviter;
    accepted.title_id = invite.title_id;
    accepted.from_game_invite = true;
    profile->SetSelfInvite(accepted);
    kernel::kernel_state()->BroadcastNotification(
        kXNotificationLiveInviteAccepted, 0);
  }

  FriendList friends_;
  bool opened_ = false;
  bool can_join_ = false;
  uint64_t inviter_ = 0;
  uint32_t title_id_ = 0;
  std::string reason_;
  Clock::time_point next_pictures_;
};

}  // namespace

std::unique_ptr<CommunityTab> MakePartyTab() {
  return std::make_unique<PartyTab>();
}

std::unique_ptr<CommunityTab> MakeFriendsTab(
    std::function<void()> manage_friends) {
  return std::make_unique<FriendsTab>(std::move(manage_friends));
}

std::unique_ptr<CommunityTab> MakeMessagesTab(
    std::function<void()> open_messages,
    std::function<void()> open_voice_messages) {
  return std::make_unique<MessagesTab>(std::move(open_messages),
                                       std::move(open_voice_messages));
}

std::unique_ptr<CommunityTab> MakeGamesTab() {
  return std::make_unique<GamesTab>();
}

}  // namespace app
}  // namespace xe
