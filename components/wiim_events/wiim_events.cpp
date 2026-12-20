#include "wiim_events.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

#include "esphome/components/network/util.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

namespace esphome {
namespace wiim_events {

static const char *const TAG = "wiim_events";

// ---------- helpers ----------

static std::string unescape_once(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '&') {
      if (s.compare(i, 4, "&lt;") == 0) { out += '<'; i += 4; continue; }
      if (s.compare(i, 4, "&gt;") == 0) { out += '>'; i += 4; continue; }
      if (s.compare(i, 6, "&quot;") == 0) { out += '"'; i += 6; continue; }
      if (s.compare(i, 6, "&apos;") == 0) { out += '\''; i += 6; continue; }
      if (s.compare(i, 5, "&amp;") == 0) { out += '&'; i += 5; continue; }
    }
    out += s[i++];
  }
  return out;
}

static std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
  return s;
}

// Finds <Tag ... val="N"/> for the Master channel (or a tag without a channel).
static int find_value(const std::string &xml, const char *tag) {
  const std::string open = std::string("<") + tag;
  size_t pos = 0;
  while ((pos = xml.find(open, pos)) != std::string::npos) {
    size_t end = xml.find('>', pos);
    if (end == std::string::npos)
      return -1;
    char next = pos + open.size() < xml.size() ? xml[pos + open.size()] : '\0';
    if (next == ' ' || next == '/') {
      std::string t = xml.substr(pos, end - pos);
      bool master = t.find("channel=") == std::string::npos || t.find("channel=\"Master\"") != std::string::npos;
      size_t v = t.find("val=\"");
      if (master && v != std::string::npos) {
        const char *val = t.c_str() + v + 5;
        if (*val == 't' || *val == 'T')
          return 1;  // "true"
        if (*val == 'f' || *val == 'F')
          return 0;  // "false"
        return atoi(val);
      }
    }
    pos = end;
  }
  return -1;
}

// ---------- setup / loop ----------

void WiimEvents::setup() {
  xTaskCreate(WiimEvents::server_task_, "wiim_srv", 4096, this, 2, nullptr);
  xTaskCreate(WiimEvents::subscription_task_, "wiim_sub", 4096, this, 1, nullptr);
}

void WiimEvents::loop() {
  // One status line a minute at INFO, so problems show up without DEBUG logging
  static uint32_t last_status = 0;
  if (millis() - last_status > 60000) {
    last_status = millis();
    std::string sid, error, ip;
    uint32_t events;
    {
      std::lock_guard<std::mutex> lock(this->mutex_);
      sid = this->sid_;
      error = this->last_error_;
      events = this->events_received_;
      ip = this->callback_ip_;
    }
    ESP_LOGD(TAG, "Status: server %s, subscription %s (callback %s:%u), messages from WiiM %u, events %u%s%s",
             this->server_ok_ ? "listening" : "NOT listening", sid.empty() ? "none" : "active",
             ip.empty() ? "?" : ip.c_str(), this->callback_port_,
             (unsigned) this->connections_.load(), (unsigned) events, error.empty() ? "" : ", last error: ",
             error.c_str());
  }
  int volume = -1, mute = -1;
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    if (this->has_volume_) {
      volume = this->pending_volume_;
      this->has_volume_ = false;
    }
    if (this->has_mute_) {
      mute = this->pending_mute_;
      this->has_mute_ = false;
    }
  }
  if (volume >= 0) {
    if (this->last_volume_ >= 0 && volume != this->last_volume_)
      this->volume_callbacks_.call(volume);
    this->last_volume_ = volume;
  }
  if (mute >= 0) {
    if (this->last_mute_ >= 0 && mute != this->last_mute_)
      this->mute_callbacks_.call(mute != 0);
    this->last_mute_ = mute;
  }
}

void WiimEvents::dump_config() {
  std::string sid, error;
  uint32_t events;
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    sid = this->sid_;
    error = this->last_error_;
    events = this->events_received_;
  }
  ESP_LOGCONFIG(TAG, "WiiM events:");
  ESP_LOGCONFIG(TAG, "  WiiM: %s:%u%s", this->host_.c_str(), this->port_, this->path_.c_str());
  ESP_LOGCONFIG(TAG, "  Callback port: %u (%s)", this->callback_port_,
                this->server_ok_ ? "listening" : "NOT listening");
  ESP_LOGCONFIG(TAG, "  Subscription timeout: %us", (unsigned) this->timeout_s_);
  ESP_LOGCONFIG(TAG, "  Subscription: %s", sid.empty() ? "none" : sid.c_str());
  ESP_LOGCONFIG(TAG, "  Connections from WiiM: %u", (unsigned) this->connections_.load());
  ESP_LOGCONFIG(TAG, "  Events received: %u", (unsigned) events);
  if (!error.empty()) {
    ESP_LOGCONFIG(TAG, "  Last error: %s", error.c_str());
  }
}

void WiimEvents::set_error_(const std::string &error) {
  std::lock_guard<std::mutex> lock(this->mutex_);
  if (error == this->last_error_)
    return;  // log each new problem once, not every retry
  this->last_error_ = error;
  if (!error.empty())
    ESP_LOGW(TAG, "%s", error.c_str());
}

// ---------- incoming events: tiny TCP server (own task) ----------

void WiimEvents::server_task_(void *arg) {
  static_cast<WiimEvents *>(arg)->serve_();
  vTaskDelete(nullptr);
}

void WiimEvents::serve_() {
  int ls = -1;
  while (true) {
    ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls >= 0) {
      int yes = 1;
      setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
      struct sockaddr_in addr {};
      addr.sin_family = AF_INET;
      addr.sin_port = htons(this->callback_port_);
      addr.sin_addr.s_addr = htonl(INADDR_ANY);
      if (bind(ls, (struct sockaddr *) &addr, sizeof(addr)) == 0 && listen(ls, 2) == 0)
        break;
      this->set_error_(std::string("event server could not listen on port ") +
                       std::to_string((unsigned) this->callback_port_) + ": " + strerror(errno));
      close(ls);
    } else {
      this->set_error_(std::string("no free socket for the event server: ") + strerror(errno));
    }
    vTaskDelay(pdMS_TO_TICKS(5000));
  }
  this->server_ok_ = true;

  while (true) {
    int c = accept(ls, nullptr, nullptr);
    if (c < 0) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    struct timeval tv {2, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string req;
    size_t header_end = std::string::npos;
    size_t content_length = 0;
    char buf[512];
    while (req.size() < 16384) {
      int r = recv(c, buf, sizeof(buf), 0);
      if (r <= 0)
        break;
      req.append(buf, r);
      if (header_end == std::string::npos) {
        header_end = req.find("\r\n\r\n");
        if (header_end != std::string::npos) {
          std::string headers = lower(req.substr(0, header_end));
          size_t p = headers.find("\r\ncontent-length:");
          if (p != std::string::npos)
            content_length = (size_t) atoi(headers.c_str() + p + 17);
        }
      }
      if (header_end != std::string::npos && req.size() >= header_end + 4 + content_length)
        break;
    }
    static const char OK[] = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    send(c, OK, sizeof(OK) - 1, 0);
    close(c);

    uint32_t n = ++this->connections_;
    std::string first_line = req.substr(0, req.find("\r\n"));
    ESP_LOGD(TAG, "Message %u from WiiM: %s (%u bytes)", (unsigned) n, first_line.c_str(), (unsigned) req.size());
    if (header_end != std::string::npos)
      this->handle_body_(req.substr(header_end + 4));
  }
}

void WiimEvents::handle_body_(const std::string &body) {
  // LastChange is XML escaped inside XML (sometimes twice)
  std::string xml = unescape_once(unescape_once(body));
  int volume = find_value(xml, "Volume");
  int mute = find_value(xml, "Mute");
  if (volume < 0 && mute < 0)
    return;
  ESP_LOGD(TAG, "Event: volume=%d mute=%d", volume, mute);
  std::lock_guard<std::mutex> lock(this->mutex_);
  this->events_received_++;
  if (volume >= 0) {
    this->pending_volume_ = volume;
    this->has_volume_ = true;
  }
  if (mute >= 0) {
    this->pending_mute_ = mute;
    this->has_mute_ = true;
  }
}

// ---------- subscription management (own task) ----------
// Renewals are unreliable on WiiM firmware (often HTTP 412), so instead of renewing,
// the bridge takes out a fresh subscription before the old one expires and then
// cancels the old one.

void WiimEvents::subscription_task_(void *arg) {
  auto *self = static_cast<WiimEvents *>(arg);
  while (true) {
    self->manage_subscription_();
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
}

void WiimEvents::manage_subscription_() {
  if (!network::is_connected() || !this->server_ok_) {
    std::lock_guard<std::mutex> lock(this->mutex_);
    this->sid_.clear();
    return;
  }
  std::string old_sid;
  uint32_t since;
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    old_sid = this->sid_;
    since = millis() - this->subscribed_at_;
  }
  if (!old_sid.empty() && since < this->timeout_s_ * 600UL)
    return;  // still well within the subscription period
  if (this->subscribe_() && !old_sid.empty())
    this->unsubscribe_(old_sid);
}

bool WiimEvents::subscribe_() {
  // {IP} is replaced in request_() by our address on the connection to the WiiM.
  // (lwIP leaves a connected UDP socket's local address at 0.0.0.0, so the TCP
  // connection itself is the reliable way to learn which address the WiiM sees.)
  std::string req = "SUBSCRIBE " + this->path_ + " HTTP/1.1\r\n";
  req += "HOST: " + this->host_ + ":" + std::to_string((unsigned) this->port_) + "\r\n";
  req += "CALLBACK: <http://{IP}:" + std::to_string((unsigned) this->callback_port_) + "/notify>\r\n";
  req += "NT: upnp:event\r\n";
  req += "TIMEOUT: Second-" + std::to_string((unsigned) this->timeout_s_) + "\r\n";
  req += "Content-Length: 0\r\nConnection: close\r\n\r\n";

  int status = 0;
  std::string sid;
  std::string ip;
  if (!this->request_(req, status, sid, &ip) || status != 200 || sid.empty()) {
    this->set_error_("subscription failed (HTTP " + std::to_string(status) + "), will retry");
    return false;
  }
  this->set_error_("");
  std::lock_guard<std::mutex> lock(this->mutex_);
  bool first = this->sid_.empty();
  this->sid_ = sid;
  this->callback_ip_ = ip;
  this->subscribed_at_ = millis();
  if (first) {
    ESP_LOGI(TAG, "Subscribed to WiiM events (SID %s, callback %s:%u)", sid.c_str(), ip.c_str(),
             this->callback_port_);
  } else {
    ESP_LOGD(TAG, "Subscription refreshed (SID %s)", sid.c_str());
  }
  return true;
}

void WiimEvents::unsubscribe_(const std::string &sid) {
  std::string req = "UNSUBSCRIBE " + this->path_ + " HTTP/1.1\r\n";
  req += "HOST: " + this->host_ + ":" + std::to_string((unsigned) this->port_) + "\r\n";
  req += "SID: " + sid + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  int status = 0;
  std::string unused;
  this->request_(req, status, unused);  // best effort
}

bool WiimEvents::request_(const std::string &request_template, int &status, std::string &sid,
                          std::string *local_ip) {
  struct sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(this->port_);
  if (inet_pton(AF_INET, this->host_.c_str(), &addr.sin_addr) != 1) {
    this->set_error_("host must be an IP address: " + this->host_);
    return false;
  }
  int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s < 0) {
    this->set_error_(std::string("no free socket for SUBSCRIBE: ") + strerror(errno));
    return false;
  }
  struct timeval tv {3, 0};
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  if (connect(s, (struct sockaddr *) &addr, sizeof(addr)) != 0) {
    this->set_error_(std::string("could not connect to WiiM: ") + strerror(errno));
    close(s);
    return false;
  }
  std::string request = request_template;
  size_t placeholder = request.find("{IP}");
  if (placeholder != std::string::npos) {
    struct sockaddr_in local {};
    socklen_t len = sizeof(local);
    char str[INET_ADDRSTRLEN] = {0};
    if (getsockname(s, (struct sockaddr *) &local, &len) != 0 ||
        inet_ntop(AF_INET, &local.sin_addr, str, sizeof(str)) == nullptr || local.sin_addr.s_addr == 0) {
      this->set_error_("could not determine own IP address");
      close(s);
      return false;
    }
    request.replace(placeholder, 4, str);
    if (local_ip != nullptr)
      *local_ip = str;
  }
  size_t sent = 0;
  while (sent < request.size()) {
    int r = send(s, request.data() + sent, request.size() - sent, 0);
    if (r <= 0) {
      close(s);
      return false;
    }
    sent += r;
  }
  std::string resp;
  char buf[256];
  int r;
  while ((r = recv(s, buf, sizeof(buf), 0)) > 0) {
    resp.append(buf, r);
    if (resp.find("\r\n\r\n") != std::string::npos)
      break;
  }
  close(s);
  if (resp.size() < 12)
    return false;
  status = atoi(resp.c_str() + 9);  // "HTTP/1.1 200 OK"

  std::string l = lower(resp);
  size_t p = l.find("\r\nsid:");
  if (p != std::string::npos) {
    size_t start = p + 6;
    while (start < resp.size() && resp[start] == ' ')
      start++;
    size_t end = resp.find("\r\n", start);
    sid = resp.substr(start, end == std::string::npos ? std::string::npos : end - start);
  }
  return true;
}

}  // namespace wiim_events
}  // namespace esphome
