/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_UTIL_NEXIA_PARTY_H_
#define XENIA_KERNEL_UTIL_NEXIA_PARTY_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace xe {
namespace kernel {

class XLiveAPI;

struct PartyMember {
  uint64_t xuid = 0;
  std::string gamertag;
  std::string game;
  uint32_t title_id = 0;
  bool in_voice = false;
  bool talking = false;
};

struct PartyInfo {
  std::string id;
  std::string name;
  uint64_t owner = 0;
  uint32_t max = 8;
  bool invite_only = false;
  bool invited = false;
  std::vector<PartyMember> members;
};

struct PartyStatus : PartyInfo {
  bool signed_in = false;
  uint64_t self = 0;
  std::string outcome;
  std::string notice;
  std::vector<PartyInfo> parties;
};

struct GameInvite {
  uint64_t inviter = 0;
  std::string gamertag;
  uint32_t title_id = 0;
  std::string game;
  std::string update;
  std::string update_hash;
  std::chrono::steady_clock::time_point arrived;
};

using PartyPicture = std::shared_ptr<const std::vector<uint8_t>>;

class NexiaParty {
 public:
  static NexiaParty& Get();

  void Refresh(XLiveAPI* live);
  void Stop();

  PartyStatus Status();
  std::vector<PartyMember> Members();
  std::vector<uint64_t> Others();
  std::vector<PartyInfo> Parties(bool* loaded);
  std::map<std::string, std::string> Invites();
  PartyPicture Picture(uint64_t xuid);
  std::string TakeMessage();
  bool busy() const { return busy_; }

  void Create() { Request("create"); }
  void Leave() { Request("leave"); }
  void Join(const std::string& id) { Request("join/" + id); }
  void Kick(uint64_t xuid);
  void Ban(uint64_t xuid);
  void Invite(uint64_t xuid);
  void InviteToGame(uint64_t inviter, std::set<uint64_t> xuids,
                    uint64_t session_id);
  void AddFriend(uint64_t xuid, const std::string& gamertag);
  void SetInviteOnly(bool invite_only);
  void Find();
  void LoadPictures(std::set<uint64_t> xuids);

  void SetInvites(std::map<std::string, std::string> invites);

  void AddGameInvite(GameInvite invite);
  std::vector<GameInvite> GameInvites();
  void RemoveGameInvite(uint64_t inviter, uint32_t title_id);

  bool voice_on() const { return voice_on_; }
  void SetVoice(bool on) { voice_on_ = on; }
  std::string VoiceState();
  bool IsMuted(uint64_t xuid);
  void SetMuted(uint64_t xuid, bool muted);

  void SetPanelOpener(std::function<void()> opener);
  bool OpenPanel();

 private:
  struct Presence {
    bool in_voice = false;
    bool talking = false;
  };

  NexiaParty() = default;

  void Request(const std::string& route);
  void Queue(std::function<void(XLiveAPI*)> task);
  void PollMain();
  void Poll(XLiveAPI* live);
  void Apply(const PartyStatus& status);
  void FetchPictures(XLiveAPI* live, const std::set<uint64_t>& xuids);
  void VoiceMain();
  void Toast(const std::string& title, const std::string& text);

  std::mutex mutex_;
  std::condition_variable wake_;
  bool refresh_ = false;
  std::deque<std::function<void(XLiveAPI*)>> tasks_;
  PartyStatus status_;
  std::vector<PartyInfo> parties_;
  bool parties_loaded_ = false;
  std::map<std::string, std::string> invites_;
  std::vector<GameInvite> game_invites_;
  std::map<uint64_t, PartyPicture> pictures_;
  std::map<uint64_t, std::chrono::steady_clock::time_point> picture_tries_;
  std::set<uint64_t> muted_;
  std::string message_;
  std::map<uint64_t, Presence> presence_;
  std::function<void()> panel_opener_;

  std::atomic<XLiveAPI*> live_{nullptr};
  std::atomic<bool> running_{false};
  std::atomic<bool> in_party_{false};
  std::atomic<bool> voice_on_{true};
  std::atomic<bool> busy_{false};

  std::mutex lifetime_mutex_;
  std::thread poll_thread_;
  std::thread voice_thread_;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_UTIL_NEXIA_PARTY_H_
