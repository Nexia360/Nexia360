/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/nexia_party.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <set>
#include <utility>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/apu/sdl/voice_chat.h"
#include "xenia/apu/siren7.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/math.h"
#include "xenia/base/memory.h"
#include "xenia/base/threading.h"
#include "xenia/emulator.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/util/nexia_transport.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/ui/imgui_host_notification.h"
#include "xenia/ui/notification_sound.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"

namespace xe {
namespace kernel {

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint16_t kPartyPort = 65021;
constexpr size_t kFramesPerPacket = 2;
constexpr size_t kFrameSamples = apu::kSiren7FrameSamples * kFramesPerPacket;
constexpr size_t kPacketHeader = 8;
constexpr size_t kAudioPacket =
    kPacketHeader + apu::kSiren7FrameBytes * kFramesPerPacket;
constexpr uint8_t kMagic[4] = {'N', 'X', 'P', 'V'};
constexpr uint8_t kVersion = 2;
constexpr uint8_t kFlagVoice = 0x01;
constexpr uint8_t kFlagAudio = 0x02;
constexpr int kSpeechPeak = 1000;
constexpr int kHangFrames = 10;
constexpr int kReorderWindow = 50;

std::vector<int16_t> Chime(double first, double second) {
  constexpr int kRate = 16000;
  constexpr int kNote = kRate * 9 / 100;
  std::vector<int16_t> samples(kRate * 28 / 100);
  for (int i = 0; i < static_cast<int>(samples.size()); ++i) {
    double value = 0.0;
    for (int note = 0; note < 2; ++note) {
      const int at = i - note * kNote;
      if (at < 0) {
        continue;
      }
      const double time = static_cast<double>(at) / kRate;
      const double attack = std::min(1.0, at / 80.0);
      value += attack * std::exp(-time * 14.0) *
               std::sin(6.283185307 * (note ? second : first) * time);
    }
    samples[i] = static_cast<int16_t>(value * 7000.0);
  }
  return samples;
}

std::string UrlEncode(const std::string& text) {
  std::string encoded;
  for (const unsigned char character : text) {
    if ((character >= '0' && character <= '9') ||
        (character >= 'A' && character <= 'Z') ||
        (character >= 'a' && character <= 'z')) {
      encoded.push_back(static_cast<char>(character));
    } else {
      encoded += fmt::format("%{:02X}", static_cast<uint32_t>(character));
    }
  }
  return encoded;
}

std::vector<uint8_t> BuildPacket(uint8_t flags, uint16_t sequence) {
  std::vector<uint8_t> packet(kPacketHeader);
  std::memcpy(packet.data(), kMagic, sizeof(kMagic));
  packet[4] = kVersion;
  packet[5] = flags;
  xe::store_and_swap<uint16_t>(packet.data() + 6, sequence);
  return packet;
}

struct Speaker {
  Clock::time_point heard;
  Clock::time_point spoke;
  uint16_t sequence = 0;
  bool in_voice = false;
  apu::Siren7Decoder decoder;
};

}  // namespace

NexiaParty& NexiaParty::Get() {
  static NexiaParty* instance = new NexiaParty();
  return *instance;
}

void NexiaParty::Refresh(XLiveAPI* live) {
  if (!live) {
    return;
  }
  std::lock_guard<std::mutex> lifetime(lifetime_mutex_);
  live_ = live;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    refresh_ = true;
  }
  if (!running_.exchange(true)) {
    poll_thread_ = std::thread(&NexiaParty::PollMain, this);
  }
  wake_.notify_all();
}

void NexiaParty::Stop() {
  std::lock_guard<std::mutex> lifetime(lifetime_mutex_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
  }
  wake_.notify_all();
  if (poll_thread_.joinable()) {
    poll_thread_.join();
  }
  live_ = nullptr;
}

std::vector<PartyMember> NexiaParty::Members() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<PartyMember> members = status_.members;
  for (PartyMember& member : members) {
    const auto presence = presence_.find(member.xuid);
    if (presence != presence_.end()) {
      member.in_voice = presence->second.in_voice;
      member.talking = presence->second.talking;
    }
  }
  return members;
}

std::vector<uint64_t> NexiaParty::Others() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<uint64_t> others;
  for (const PartyMember& member : status_.members) {
    if (member.xuid != status_.self) {
      others.push_back(member.xuid);
    }
  }
  return others;
}

PartyStatus NexiaParty::Status() {
  std::vector<PartyMember> members = Members();
  std::lock_guard<std::mutex> lock(mutex_);
  PartyStatus status = status_;
  if (members.size() == status.members.size()) {
    status.members = std::move(members);
  }
  return status;
}

std::vector<PartyInfo> NexiaParty::Parties(bool* loaded) {
  std::lock_guard<std::mutex> lock(mutex_);
  *loaded = parties_loaded_;
  return parties_;
}

std::map<std::string, std::string> NexiaParty::Invites() {
  std::lock_guard<std::mutex> lock(mutex_);
  return invites_;
}

PartyPicture NexiaParty::Picture(uint64_t xuid) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = pictures_.find(xuid);
  return it != pictures_.end() ? it->second : nullptr;
}

std::string NexiaParty::TakeMessage() {
  std::lock_guard<std::mutex> lock(mutex_);
  return std::exchange(message_, std::string());
}

void NexiaParty::Kick(uint64_t xuid) {
  Request(fmt::format("kick/{:016X}", xuid));
}

void NexiaParty::Ban(uint64_t xuid) {
  Request(fmt::format("ban/{:016X}", xuid));
}

void NexiaParty::Invite(uint64_t xuid) {
  Request(fmt::format("invite/{:016X}", xuid));
}

void NexiaParty::InviteToGame(uint64_t inviter, std::set<uint64_t> xuids,
                              uint64_t session_id) {
  busy_ = true;
  Queue([this, inviter, xuids = std::move(xuids), session_id](XLiveAPI* live) {
    const bool sent =
        !xuids.empty() && live->InviteSend(inviter, xuids, session_id);
    busy_ = false;
    std::lock_guard<std::mutex> lock(mutex_);
    message_ = sent ? "Game invite sent." : "The game invite couldn't be sent.";
  });
}

void NexiaParty::AddFriend(uint64_t xuid, const std::string& gamertag) {
  busy_ = true;
  Queue([this, xuid, gamertag](XLiveAPI* live) {
    const uint32_t outcome = xam::RequestHubFriend(0, xuid, gamertag);
    busy_ = false;
    std::lock_guard<std::mutex> lock(mutex_);
    message_ = outcome == 0   ? gamertag + " is now your friend."
               : outcome == 1 ? "Friend request sent."
                              : "The friend request couldn't be sent.";
  });
}

void NexiaParty::SetInviteOnly(bool invite_only) {
  Request(invite_only ? "options/invited" : "options/anyone");
}

void NexiaParty::Find() {
  Queue([this](XLiveAPI* live) {
    auto found = live->PartyRequest("list");
    std::set<uint64_t> owners;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      parties_loaded_ = true;
      if (!found) {
        return;
      }
      parties_ = std::move(found->parties);
      for (const PartyInfo& party : parties_) {
        owners.insert(party.owner);
      }
    }
    FetchPictures(live, owners);
  });
}

void NexiaParty::LoadPictures(std::set<uint64_t> xuids) {
  Queue([this, xuids = std::move(xuids)](XLiveAPI* live) {
    FetchPictures(live, xuids);
  });
}

void NexiaParty::FetchPictures(XLiveAPI* live,
                               const std::set<uint64_t>& xuids) {
  std::set<uint64_t> missing;
  {
    const auto now = Clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    for (const uint64_t xuid : xuids) {
      const auto tried = picture_tries_.find(xuid);
      if (!pictures_.count(xuid) &&
          (tried == picture_tries_.end() ||
           now - tried->second > std::chrono::minutes(1))) {
        picture_tries_[xuid] = now;
        missing.insert(xuid);
      }
    }
  }
  if (missing.empty()) {
    return;
  }
  auto pictures = live->GetHubGamerpics(missing);
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& [xuid, png] : pictures) {
    if (!png.empty()) {
      pictures_[xuid] =
          std::make_shared<const std::vector<uint8_t>>(std::move(png));
    }
  }
}

void NexiaParty::SetInvites(std::map<std::string, std::string> invites) {
  std::vector<std::string> arrived;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [id, from] : invites) {
      if (!invites_.count(id)) {
        arrived.push_back(from);
      }
    }
    invites_ = std::move(invites);
  }
  for (const std::string& from : arrived) {
    Toast(from, "invited you to an Xbox Live Party");
  }
}

void NexiaParty::AddGameInvite(GameInvite invite) {
  invite.arrived = Clock::now();
  Toast(invite.gamertag, invite.game.empty()
                             ? std::string("invited you to a game")
                             : "invited you to play " + invite.game);
  std::lock_guard<std::mutex> lock(mutex_);
  std::erase_if(game_invites_, [&invite](const GameInvite& entry) {
    return entry.inviter == invite.inviter && entry.title_id == invite.title_id;
  });
  game_invites_.insert(game_invites_.begin(), std::move(invite));
}

std::vector<GameInvite> NexiaParty::GameInvites() {
  const auto now = Clock::now();
  std::lock_guard<std::mutex> lock(mutex_);
  std::erase_if(game_invites_, [now](const GameInvite& entry) {
    return now - entry.arrived > std::chrono::hours(1);
  });
  return game_invites_;
}

void NexiaParty::RemoveGameInvite(uint64_t inviter, uint32_t title_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::erase_if(game_invites_, [&](const GameInvite& entry) {
    return entry.inviter == inviter && entry.title_id == title_id;
  });
}

bool NexiaParty::IsMuted(uint64_t xuid) {
  std::lock_guard<std::mutex> lock(mutex_);
  return muted_.count(xuid) != 0;
}

void NexiaParty::SetMuted(uint64_t xuid, bool muted) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (muted) {
    muted_.insert(xuid);
  } else {
    muted_.erase(xuid);
  }
}

void NexiaParty::SetPanelOpener(std::function<void()> opener) {
  std::lock_guard<std::mutex> lock(mutex_);
  panel_opener_ = std::move(opener);
}

bool NexiaParty::OpenPanel() {
  std::function<void()> opener;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    opener = panel_opener_;
  }
  if (!opener) {
    return false;
  }
  opener();
  return true;
}

void NexiaParty::Queue(std::function<void(XLiveAPI*)> task) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) {
      return;
    }
    tasks_.push_back(std::move(task));
  }
  wake_.notify_all();
}

void NexiaParty::Request(const std::string& route) {
  if (!running_) {
    std::lock_guard<std::mutex> lock(mutex_);
    message_ = "Sign in to Nexia Hub to use Xbox Live Party.";
    return;
  }
  busy_ = true;
  Queue([this, route](XLiveAPI* live) {
    const auto status = live->PartyRequest(route);
    busy_ = false;
    static const std::map<std::string, std::string> kFailures = {
        {"full", "That party is full."},
        {"banned", "You're banned from that party."},
        {"inviteonly", "That party is invite only."},
        {"denied", "You can't do that in this party."},
        {"gone", "That player or party is no longer there."},
        {"signedout", "Sign in to Xbox Live to use Party."},
    };
    std::string message;
    if (!status) {
      message = "Nexia Hub couldn't be reached.";
    } else {
      const auto failure = kFailures.find(status->outcome);
      if (failure != kFailures.end()) {
        message = failure->second;
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      message_ = message;
      if (route.starts_with("join/") && message.empty()) {
        invites_.erase(route.substr(5));
      }
    }
    if (status && (message.empty() || !status->members.empty())) {
      Apply(*status);
    }
  });
}

std::string NexiaParty::VoiceState() {
  XLiveAPI* live = live_;
  if (!live || !live->transport()->is_ready()) {
    return "unavailable";
  }
  if (!apu::sdl::VoiceChat::Get().enabled()) {
    return "disabled";
  }
  return voice_on_ ? "on" : "off";
}

void NexiaParty::Toast(const std::string& title, const std::string& text) {
  KernelState* state = kernel_state();
  if (!state || !state->emulator()) {
    return;
  }
  auto* window = state->emulator()->display_window();
  auto* drawer = state->emulator()->imgui_drawer();
  if (!window || !drawer) {
    return;
  }
  window->app_context().CallInUIThread([drawer, title, text]() {
    new xe::ui::HostNotificationWindow(drawer, title, text, 0);
  });
}

void NexiaParty::PollMain() {
  xe::threading::set_name("Nexia Party");

  while (running_) {
    std::deque<std::function<void(XLiveAPI*)>> tasks;
    bool poll = false;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      const auto ready = [this]() {
        return refresh_ || !tasks_.empty() || !running_;
      };
      if (in_party_) {
        wake_.wait_for(lock, std::chrono::seconds(3), ready);
      } else {
        wake_.wait(lock, ready);
      }
      tasks.swap(tasks_);
      poll = refresh_ || tasks.empty();
      refresh_ = false;
    }
    if (!running_) {
      break;
    }

    const auto update_voice = [this]() {
      if (in_party_ && !voice_thread_.joinable()) {
        voice_thread_ = std::thread(&NexiaParty::VoiceMain, this);
      } else if (!in_party_ && voice_thread_.joinable()) {
        voice_thread_.join();
      }
    };

    XLiveAPI* live = live_;
    for (const auto& task : tasks) {
      if (running_) {
        task(live);
        update_voice();
      }
    }
    if (poll) {
      Poll(live);
      update_voice();
    }
  }

  in_party_ = false;
  if (voice_thread_.joinable()) {
    voice_thread_.join();
  }
}

void NexiaParty::Poll(XLiveAPI* live) {
  std::string route = "mine";
  KernelState* state = kernel_state();
  if (state && state->emulator()) {
    const uint32_t title_id = state->title_id();
    route += fmt::format("?title={:08X}", title_id);
    if (title_id && title_id != kDashboardID) {
      route += "&name=" + UrlEncode(state->emulator()->presence_title_name());
    }
  }
  const auto status = live->PartyRequest(route);
  if (!status) {
    return;
  }
  Apply(*status);

  std::set<uint64_t> members;
  for (const PartyMember& member : status->members) {
    members.insert(member.xuid);
  }
  FetchPictures(live, members);
}

void NexiaParty::Apply(const PartyStatus& status) {
  std::vector<std::string> joined;
  std::vector<std::string> left;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    std::map<uint64_t, std::string> before;
    for (const PartyMember& member : status_.members) {
      before[member.xuid] = member.gamertag;
    }
    const bool same_party = !status_.members.empty() && status_.id == status.id;
    for (const PartyMember& member : status.members) {
      if (!before.erase(member.xuid)) {
        changed = true;
        if (same_party) {
          joined.push_back(member.gamertag);
        }
      }
    }
    changed |= !before.empty();
    if (same_party && !status.members.empty()) {
      for (const auto& [xuid, gamertag] : before) {
        left.push_back(gamertag);
      }
    }
    if (status.members.empty()) {
      presence_.clear();
    }
    status_ = status;
    in_party_ = !status_.members.empty();
  }

  if (status.notice == "kicked") {
    Toast("Kicked from", "Xbox Live Party");
  } else if (status.notice == "banned") {
    Toast("Banned from", "Xbox Live Party");
  }
  if (!joined.empty() || !left.empty()) {
    const std::vector<int16_t> chime =
        joined.empty() ? Chime(1046.5, 698.5) : Chime(698.5, 1046.5);
    if (!ui::PlayNotificationSound(chime, 16000)) {
      apu::sdl::VoiceChat::Get().PlayPartyPcm(0, chime.data(), chime.size());
    }
  }
  for (const std::string& gamertag : joined) {
    Toast(gamertag, "joined your Xbox Live Party");
  }
  for (const std::string& gamertag : left) {
    Toast(gamertag, "left your Xbox Live Party");
  }

  if (changed && kernel_state()) {
    kernel_state()->BroadcastNotification(kXNotificationPartyMembersChanged, 0);
  }
}

void NexiaParty::VoiceMain() {
  xe::threading::set_name("Nexia Party Voice");

  NexiaTransport* transport = live_.load()->transport();
  auto& voice = apu::sdl::VoiceChat::Get();
  const uint16_t port = xe::byte_swap(kPartyPort);

  transport->ClaimPort(port);

  std::map<uint64_t, Speaker> speakers;
  std::vector<int16_t> captured;
  apu::Siren7Encoder encoder;
  uint64_t cursor = 0;
  uint16_t sequence = 0;
  int hang = 0;
  bool held = false;
  bool announced = false;
  Clock::time_point last_hello;
  uint64_t self = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    self = status_.self;
  }

  const auto send = [&](uint64_t xuid, const std::vector<uint8_t>& packet) {
    transport->SendTo(xuid, port, port, packet.data(), packet.size());
  };

  while (running_ && in_party_) {
    xe::threading::Sleep(std::chrono::milliseconds(10));

    const auto now = Clock::now();
    const std::vector<uint64_t> others = Others();
    const std::set<uint64_t> allowed(others.begin(), others.end());

    const bool want = voice_on_ && voice.enabled();
    if (want != held) {
      if (want) {
        voice.AddRef();
        cursor = voice.capture_position();
        captured.clear();
        encoder.Reset();
      } else {
        voice.ClearPartyPcm();
        voice.Release();
      }
      held = want;
    }

    std::erase_if(speakers, [&](const auto& entry) {
      if (allowed.count(entry.first)) {
        return false;
      }
      voice.ClearPartyPcm(entry.first);
      return true;
    });

    NexiaTransport::Datagram datagram;
    while (transport->PopDatagram(port, &datagram)) {
      const uint8_t* data = datagram.payload();
      const size_t size = datagram.payload_size();
      if (allowed.count(datagram.xuid) && size >= kPacketHeader &&
          std::memcmp(data, kMagic, sizeof(kMagic)) == 0 &&
          data[4] == kVersion) {
        Speaker& speaker = speakers[datagram.xuid];
        const uint16_t received = xe::load_and_swap<uint16_t>(data + 6);
        const int step = static_cast<int16_t>(received - speaker.sequence);
        const bool restarted = !speaker.in_voice ||
                               now - speaker.heard > std::chrono::seconds(5) ||
                               step < -kReorderWindow;
        const bool fresh = restarted || step > 0;
        if (restarted) {
          speaker.sequence = received;
        }
        speaker.heard = now;
        speaker.in_voice = (data[5] & kFlagVoice) != 0;
        if ((data[5] & kFlagAudio) && size == kAudioPacket && fresh) {
          if (now - speaker.spoke > std::chrono::milliseconds(500)) {
            speaker.decoder.Reset();
          }
          speaker.sequence = received;
          speaker.spoke = now;
          if (held && !IsMuted(datagram.xuid)) {
            int16_t pcm[kFrameSamples];
            for (size_t i = 0; i < kFramesPerPacket; ++i) {
              speaker.decoder.Decode(
                  data + kPacketHeader + i * apu::kSiren7FrameBytes,
                  pcm + i * apu::kSiren7FrameSamples);
            }
            voice.PlayPartyPcm(datagram.xuid, pcm, kFrameSamples);
          }
        }
      }
      transport->ReturnBuffer(std::move(datagram.data));
      datagram = {};
    }

    std::vector<uint64_t> listeners;
    for (auto& [xuid, speaker] : speakers) {
      if (now - speaker.heard > std::chrono::seconds(10)) {
        speaker.in_voice = false;
      }
      if (speaker.in_voice) {
        listeners.push_back(xuid);
      }
    }
    voice.SetGameCaptureMuted(held && !listeners.empty());

    if (held != announced || now - last_hello > std::chrono::seconds(2)) {
      const auto hello = BuildPacket(held ? kFlagVoice : 0, sequence);
      for (const uint64_t xuid : others) {
        send(xuid, hello);
      }
      last_hello = now;
      announced = held;
    }

    if (held) {
      int16_t buffer[1600];
      const size_t read =
          voice.ReadCaptureSince(cursor, buffer, xe::countof(buffer));
      captured.insert(captured.end(), buffer, buffer + read);
      while (captured.size() >= kFrameSamples) {
        int peak = 0;
        for (size_t i = 0; i < kFrameSamples; ++i) {
          peak = std::max(peak, std::abs(static_cast<int>(captured[i])));
        }
        hang = peak >= kSpeechPeak ? kHangFrames : std::max(hang - 1, 0);
        if (listeners.empty()) {
          encoder.Reset();
        } else {
          auto packet = BuildPacket(kFlagVoice | kFlagAudio,
                                    static_cast<uint16_t>(sequence + 1));
          packet.resize(kAudioPacket);
          for (size_t i = 0; i < kFramesPerPacket; ++i) {
            encoder.Encode(
                captured.data() + i * apu::kSiren7FrameSamples,
                packet.data() + kPacketHeader + i * apu::kSiren7FrameBytes);
          }
          if (hang) {
            ++sequence;
            for (const uint64_t xuid : listeners) {
              send(xuid, packet);
            }
          }
        }
        captured.erase(captured.begin(), captured.begin() + kFrameSamples);
      }
    } else {
      hang = 0;
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      presence_.clear();
      presence_[self] = {held, hang > 0};
      for (const auto& [xuid, speaker] : speakers) {
        presence_[xuid] = {
            speaker.in_voice,
            speaker.in_voice &&
                now - speaker.spoke < std::chrono::milliseconds(300)};
      }
    }
  }

  const auto goodbye = BuildPacket(0, sequence);
  for (const auto& [xuid, speaker] : speakers) {
    send(xuid, goodbye);
  }
  voice.SetGameCaptureMuted(false);
  if (held) {
    voice.ClearPartyPcm();
    voice.Release();
  }
  transport->ReleasePort(port);
}

}  // namespace kernel
}  // namespace xe
