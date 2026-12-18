#include "core/plugin_sync.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <set>

#include "core/sha256.h"

namespace reacollab {

namespace {

std::string Lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Groups the uses of one plugin across tracks.
std::string Identity(const plugins::FxUse& fx) {
  return fx.format + "|" + Lower(fx.format == "JS" ? fx.file : (fx.name.empty() ? fx.file : fx.name));
}



}  // namespace

bool TransferActive(TransferState s) {
  return s == TransferState::Waiting || s == TransferState::Offered || s == TransferState::Downloading ||
         s == TransferState::Installing || s == TransferState::Asked || s == TransferState::Packing ||
         s == TransferState::Uploading || s == TransferState::Sent;
}

std::string FormatSize(uint64_t bytes) {
  char buf[32];
  const double kb = double(bytes) / 1024.0, mb = kb / 1024.0;
  if (bytes < 1024) std::snprintf(buf, sizeof buf, "%u bytes", unsigned(bytes));
  else if (mb < 1) std::snprintf(buf, sizeof buf, "%.0f KB", kb);
  else if (mb < 1024) std::snprintf(buf, sizeof buf, "%.1f MB", mb);
  else std::snprintf(buf, sizeof buf, "%.1f GB", mb / 1024);
  return buf;
}

const char* ToString(TransferState s) {
  switch (s) {
    case TransferState::Waiting: return "waiting for the owner";
    case TransferState::Offered: return "ready to install";
    case TransferState::Downloading: return "downloading";
    case TransferState::Installing: return "installing";
    case TransferState::Installed: return "installed";
    case TransferState::Asked: return "asked";
    case TransferState::Packing: return "packing";
    case TransferState::Uploading: return "uploading";
    case TransferState::Sent: return "sent";
    case TransferState::Received: return "received";
    case TransferState::Declined: return "declined";
    case TransferState::Failed: return "failed";
  }
  return "?";
}

PluginSync::PluginSync(SessionClient& client, PluginHost& host, Clock clock)
    : client_(client), host_(host), clock_(std::move(clock)) {}

void PluginSync::Tell(const std::string& text) { client_.AddNotice(Notice{clock_(), {}, {}, text}); }

void PluginSync::SetLocalManifest(proto::UserManifest m) {
  if (m.platform.empty()) m.platform = plugins::Platform();
  if (m.arch.empty()) m.arch = plugins::Arch();
  local_ = std::move(m);
  hasManifest_ = true;
  SendManifest();
}

void PluginSync::SendManifest() {
  if (!hasManifest_ || client_.State() != ConnState::Connected) return;
  client_.SendText(proto::MakePluginManifest(client_.NextRequestId(), local_));
}

void PluginSync::SetProjectStates(const std::map<std::string, LocalObject>& states) {
  std::set<std::string> seen;
  for (const auto& [key, lo] : states) {
    if (lo.object.type != "track") continue;
    seen.insert(lo.object.id);
    const std::string h = Sha256Hex(lo.state);
    auto it = stateHashes_.find(lo.object.id);
    if (it != stateHashes_.end() && it->second == h) continue;
    stateHashes_[lo.object.id] = h;
    fxByTrack_[lo.object.id] = plugins::ParseFx(lo.state);
  }
  for (auto it = fxByTrack_.begin(); it != fxByTrack_.end();) {
    if (seen.count(it->first)) {
      ++it;
    } else {
      stateHashes_.erase(it->first);
      it = fxByTrack_.erase(it);
    }
  }
}

std::vector<MissingPlugin> PluginSync::Missing() const {
  std::vector<MissingPlugin> out;
  if (!hasManifest_) return out;
  std::map<std::string, size_t> index;
  for (const auto& [track, list] : fxByTrack_) {
    for (const auto& fx : list) {
      if (fx.format.empty() || plugins::Find(local_.plugins, fx)) continue;
      const std::string id = Identity(fx);
      auto it = index.find(id);
      if (it == index.end()) {
        it = index.emplace(id, out.size()).first;
        MissingPlugin m;
        m.fx = fx;
        m.fx.guid.clear();
        for (const auto& [user, man] : client_.Manifests()) {
          if (user == client_.UserId()) continue;
          if (const auto* e = plugins::Find(man.plugins, fx)) {
            PluginOwner o;
            o.userId = user;
            const auto* u = client_.FindUser(user);
            o.online = u && u->online;
            o.incompatible = plugins::IncompatibleReason(e->format, man.platform, man.arch);
            o.entry = *e;
            m.owners.push_back(std::move(o));
          }
        }
        out.push_back(std::move(m));
      }
      auto& tracks = out[it->second].tracks;
      if (std::find(tracks.begin(), tracks.end(), track) == tracks.end()) tracks.push_back(track);
    }
  }
  return out;
}

std::vector<VersionWarning> PluginSync::VersionWarnings() const {
  std::vector<VersionWarning> out;
  if (!hasManifest_) return out;
  std::map<std::string, size_t> index;
  for (const auto& [track, list] : fxByTrack_) {
    for (const auto& fx : list) {
      const auto* mine = plugins::Find(local_.plugins, fx);
      if (!mine || mine->version.empty()) continue;
      const std::string id = Identity(fx);
      auto it = index.find(id);
      if (it == index.end()) {
        VersionWarning w;
        w.fx = fx;
        w.fx.guid.clear();
        w.mine = mine->version;
        for (const auto& [user, man] : client_.Manifests()) {
          if (user == client_.UserId()) continue;
          if (const auto* e = plugins::Find(man.plugins, fx); e && !e->version.empty() && e->version != mine->version)
            w.others.emplace_back(user, e->version);
        }
        if (w.others.empty()) {
          index.emplace(id, SIZE_MAX);
          continue;
        }
        it = index.emplace(id, out.size()).first;
        out.push_back(std::move(w));
      }
      if (it->second == SIZE_MAX) continue;
      auto& tracks = out[it->second].tracks;
      if (std::find(tracks.begin(), tracks.end(), track) == tracks.end()) tracks.push_back(track);
    }
  }
  return out;
}

Transfer* PluginSync::Find(const std::string& id) {
  for (auto& t : transfers_)
    if (t.id == id) return &t;
  return nullptr;
}

const Transfer* PluginSync::FindTransfer(const std::string& id) const {
  for (const auto& t : transfers_)
    if (t.id == id) return &t;
  return nullptr;
}

void PluginSync::Set(Transfer& t, TransferState s, std::string message) {
  t.state = s;
  t.message = std::move(message);
  t.time = clock_();
}

void PluginSync::Fail(Transfer& t, const std::string& why) {
  if (!t.packagePath.empty()) {
    host_.RemovePackage(t.packagePath);
    t.packagePath.clear();
  }
  Set(t, TransferState::Failed, why);
  Tell("Plugin " + t.plugin.name + ": " + why);
}

// ---------------------------------------------------------------------------
// Requester
// ---------------------------------------------------------------------------

std::string PluginSync::Request(const plugins::FxUse& fx, const std::string& owner) {
  if (client_.State() != ConnState::Connected) {
    Tell("Not connected.");
    return {};
  }
  auto m = client_.Manifests().find(owner);
  const proto::PluginEntry* e = m == client_.Manifests().end() ? nullptr : plugins::Find(m->second.plugins, fx);
  if (!e) {
    Tell(Name(owner) + " does not have " + fx.Display() + ".");
    return {};
  }
  if (auto why = plugins::IncompatibleReason(e->format, m->second.platform, m->second.arch); !why.empty()) {
    Tell(Name(owner) + "'s " + fx.Display() + " cannot be used here: " + why + ".");
    return {};
  }
  for (const auto& t : transfers_)
    if (t.mine && t.peer == owner && t.plugin == *e && TransferActive(t.state)) return t.id;

  Transfer t;
  t.id = proto::NewUuid();
  t.mine = true;
  t.peer = owner;
  t.plugin = *e;
  t.state = TransferState::Waiting;
  t.time = clock_();
  const std::string msgId = client_.NextRequestId();
  messageIds_[msgId] = t.id;
  client_.SendText(proto::MakePluginRequest(msgId, t.id, owner, *e));
  transfers_.push_back(std::move(t));
  return transfers_.back().id;
}

void PluginSync::Accept(const std::string& id) {
  Transfer* t = Find(id);
  if (!t || !t->mine || t->state != TransferState::Offered) return;
  if (auto why = plugins::IncompatibleReason(t->package.format, t->package.platform, t->package.arch); !why.empty()) {
    Fail(*t, "the package cannot be used here: " + why);
    return;
  }
  if (t->package.size > maxSize_) {
    Fail(*t, "the package (" + FormatSize(t->package.size) + ") is larger than the limit (" + FormatSize(maxSize_) + ")");
    return;
  }
  Set(*t, TransferState::Downloading);
  host_.DownloadPackage(t->package.hash);
}

void PluginSync::Discard(const std::string& id) {
  Transfer* t = Find(id);
  if (!t || !t->mine || !(t->state == TransferState::Waiting || t->state == TransferState::Offered)) return;
  client_.SendText(proto::MakePluginDecline(client_.NextRequestId(), t->id, "discarded"));
  if (!t->packagePath.empty()) host_.RemovePackage(t->packagePath);
  t->packagePath.clear();
  Set(*t, TransferState::Declined, "discarded");
}

void PluginSync::OnPackageDownloaded(const std::string& hash, std::optional<std::string> path) {
  for (auto& t : transfers_) {
    if (!t.mine || t.state != TransferState::Downloading || t.package.hash != hash) continue;
    if (!path) {
      Fail(t, "the download failed");
      client_.SendText(proto::MakePluginDecline(client_.NextRequestId(), t.id, "download failed"));
      continue;
    }
    t.packagePath = *path;
    Set(t, TransferState::Installing);
    host_.Install(t.id, *path, t.package);
  }
}

void PluginSync::OnInstalled(const std::string& job, bool ok, const std::string& message) {
  Transfer* t = Find(job);
  if (!t || !t->mine || t->state != TransferState::Installing) return;
  if (!ok) {
    client_.SendText(proto::MakePluginDecline(client_.NextRequestId(), t->id, "install failed: " + message));
    Fail(*t, "installing failed: " + message);
    return;
  }
  client_.SendText(proto::MakePluginReceived(client_.NextRequestId(), t->id));
  host_.RemovePackage(t->packagePath);
  t->packagePath.clear();
  Set(*t, TransferState::Installed, message);
  Tell("Installed " + t->plugin.name + (message.empty() ? "" : " (" + message + ")") + ". Rescanning plug-ins.");
  host_.Rescan(t->plugin);
  host_.ReloadTracksUsing(t->plugin);
}

// ---------------------------------------------------------------------------
// Owner
// ---------------------------------------------------------------------------

void PluginSync::Send(const std::string& id, const std::vector<std::string>& extras) {
  Transfer* t = Find(id);
  if (!t || t->mine || t->state != TransferState::Asked) return;
  PackJob j;
  j.plugin = t->plugin;
  j.items = host_.PluginFiles(t->plugin);
  j.extras = extras;
  j.maxSize = maxSize_;
  if (j.items.empty()) {
    client_.SendText(proto::MakePluginDecline(client_.NextRequestId(), t->id, "the plugin's files were not found"));
    Fail(*t, "its files were not found on this machine");
    return;
  }
  Set(*t, TransferState::Packing);
  host_.Pack(t->id, j);
}

void PluginSync::Decline(const std::string& id, const std::string& reason) {
  Transfer* t = Find(id);
  if (!t || t->mine || !(t->state == TransferState::Asked || t->state == TransferState::Sent)) return;
  client_.SendText(proto::MakePluginDecline(client_.NextRequestId(), t->id, reason));
  if (!t->packagePath.empty()) host_.RemovePackage(t->packagePath);
  t->packagePath.clear();
  Set(*t, TransferState::Declined, reason);
}

void PluginSync::OnPacked(const std::string& job, std::optional<Packed> p, const std::string& error) {
  Transfer* t = Find(job);
  if (!t || t->mine || t->state != TransferState::Packing) {
    if (p) host_.RemovePackage(p->path);
    return;
  }
  if (!p) {
    client_.SendText(proto::MakePluginDecline(client_.NextRequestId(), t->id, "packing failed"));
    Fail(*t, "packing failed: " + error);
    return;
  }
  t->packagePath = p->path;
  if (p->size > maxSize_) {
    client_.SendText(proto::MakePluginDecline(client_.NextRequestId(), t->id, "too large"));
    Fail(*t, "the package (" + FormatSize(p->size) + ") is larger than the limit (" + FormatSize(maxSize_) + ")");
    return;
  }
  t->package = proto::PluginPackage{p->hash, p->size, t->plugin.format, t->plugin.name, t->plugin.version,
                                    local_.platform.empty() ? plugins::Platform() : local_.platform,
                                    local_.arch.empty() ? plugins::Arch() : local_.arch};
  if (t->plugin.format == "JS") t->package.platform = t->package.arch = "any";
  Set(*t, TransferState::Uploading);
  host_.UploadPackage(p->hash, p->path);
}

void PluginSync::OnPackageUploaded(const std::string& hash, bool ok) {
  for (auto& t : transfers_) {
    if (t.mine || t.state != TransferState::Uploading || t.package.hash != hash) continue;
    if (!ok) {
      client_.SendText(proto::MakePluginDecline(client_.NextRequestId(), t.id, "upload failed"));
      Fail(t, "the upload failed");
      continue;
    }
    const std::string msgId = client_.NextRequestId();
    messageIds_[msgId] = t.id;
    client_.SendText(proto::MakePluginOffer(msgId, t.id, t.package));
    Set(t, TransferState::Sent);
  }
}

void PluginSync::Dismiss(const std::string& id) {
  transfers_.erase(std::remove_if(transfers_.begin(), transfers_.end(),
                                  [&](const Transfer& t) { return t.id == id && !TransferActive(t.state); }),
                   transfers_.end());
}

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------

void PluginSync::OnSessionStarted() { SendManifest(); }

void PluginSync::OnSessionEnded() {
  for (auto& t : transfers_)
    if (!t.packagePath.empty()) host_.RemovePackage(t.packagePath);
  transfers_.clear();
  messageIds_.clear();
}

void PluginSync::OnSessionMessage(const proto::Incoming& in) {
  try {
    if (in.type == "error") {
      auto it = messageIds_.find(in.id);
      if (it == messageIds_.end()) return;
      const std::string id = it->second;
      messageIds_.erase(it);
      if (Transfer* t = Find(id); t && TransferActive(t->state)) Fail(*t, proto::ParseError(in.body).message);
      return;
    }
    if (in.type.rfind("plugin.", 0) != 0 || in.type == "plugin.manifest") return;
    const proto::PluginMessage m = proto::ParsePluginMessage(in.body);
    if (m.requestId.empty()) return;
    Transfer* t = Find(m.requestId);

    if (in.type == "plugin.request") {
      if (t) return;  // duplicate
      Transfer n;
      n.id = m.requestId;
      n.peer = m.from;
      n.plugin = m.plugin;
      n.state = TransferState::Asked;
      n.time = clock_();
      for (const auto& item : host_.PluginFiles(m.plugin)) n.files.push_back(item.path);
      if (n.files.empty()) n.message = "its files were not found on this machine";
      transfers_.push_back(std::move(n));
      Tell(Name(m.from) + " asks you for the plugin " + m.plugin.name + ". Open the Plugins window to answer.");
    } else if (in.type == "plugin.offer") {
      if (!t || !t->mine || t->peer != m.from || t->state != TransferState::Waiting) return;
      t->package = m.package;
      std::string note;
      if (auto why = plugins::IncompatibleReason(m.package.format, m.package.platform, m.package.arch); !why.empty())
        note = "cannot be used here: " + why;
      else if (m.package.size > maxSize_)
        note = "larger than the limit (" + FormatSize(maxSize_) + ")";
      Set(*t, TransferState::Offered, note);
      Tell(Name(m.from) + " sent " + t->plugin.name + " (" + FormatSize(m.package.size) +
           "). Open the Plugins window to install it.");
    } else if (in.type == "plugin.decline") {
      if (!t || t->peer != m.from || !TransferActive(t->state)) return;
      if (!t->packagePath.empty()) host_.RemovePackage(t->packagePath);
      t->packagePath.clear();
      const std::string why = m.reason.empty() ? std::string("no reason given") : m.reason;
      Set(*t, TransferState::Declined, why);
      Tell(Name(m.from) + (t->mine ? " declined your request for " : " did not take ") + t->plugin.name + ": " + why);
    } else if (in.type == "plugin.received") {
      if (!t || t->mine || t->peer != m.from) return;
      if (!t->packagePath.empty()) host_.RemovePackage(t->packagePath);
      t->packagePath.clear();
      Set(*t, TransferState::Received);
    }
  } catch (const nlohmann::json::exception&) {
  }
}

}  // namespace reacollab
