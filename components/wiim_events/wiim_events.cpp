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
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = this->callback_port_;
  cfg.ctrl_port = this->callback_port_ + 1;  // avoid clashing with another httpd instance
  cfg.max_uri_handlers = 2;
  cfg.max_open_sockets = 2;   // only the WiiM connects; keeps the socket budget small
  cfg.lru_purge_enable = true;
  cfg.stack_size = 4096;
  esp_err_t err = httpd_start(&this->server_, &cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Could not start event server on port %u: %s", this->callback_port_, esp_err_to_name(err));
    this->set_error_(std::string("event server failed to start: ") + esp_err_to_name(err));
    this->mark_failed();
    return;
  }
  this->server_ok_ = true;
  httpd_uri_t uri{};
  uri.uri = "/notify";
  uri.method = HTTP_NOTIFY;
  uri.handler = WiimEvents::notify_handler_;
  uri.user_ctx = this;
  httpd_register_uri_handler(this->server_, &uri);

  xTaskCreate(WiimEvents::subscription_task_, "wiim_sub", 4096, this, 1, nullptr);
}

void WiimEvents::loop() {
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
  ESP_LOGCONFIG(TAG, "  Callback port: %u (%s)", this->callback_port_, this->server_ok_ ? "running" : "NOT running");
  ESP_LOGCONFIG(TAG, "  Subscription timeout: %us", (unsigned) this->timeout_s_);
  ESP_LOGCONFIG(TAG, "  Subscription: %s", sid.empty() ? "none" : sid.c_str());
  ESP_LOGCONFIG(TAG, "  Events received: %u", (unsigned) events);
  if (!error.empty())
    ESP_LOGCONFIG(TAG, "  Last error: %s", error.c_str());
}

void WiimEvents::set_error_(const std::string &error) {
  std::lock_guard<std::mutex> lock(this->mutex_);
  if (error == this->last_error_)
    return;  // log each new problem once, not every retry
  this->last_error_ = error;
  if (!error.empty())
    ESP_LOGW(TAG, "%s", error.c_str());
}

// ---------- incoming events (HTTP server task) ----------

esp_err_t WiimEvents::notify_handler_(httpd_req_t *req) {
  auto *self = static_cast<WiimEvents *>(req->user_ctx);
  size_t len = std::min<size_t>(req->content_len, 8192);
  std::string body(len, '\0');
  size_t got = 0;
  int retries = 0;
  while (got < len) {
    int r = httpd_req_recv(req, &body[got], len - got);
    if (r == HTTPD_SOCK_ERR_TIMEOUT && retries++ < 3)
      continue;
    if (r <= 0)
      break;
    got += r;
  }
  body.resize(got);
  httpd_resp_send(req, nullptr, 0);  // 200 OK
  self->handle_body_(body);
  return ESP_OK;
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

void WiimEvents::subscription_task_(void *arg) {
  auto *self = static_cast<WiimEvents *>(arg);
  while (true) {
    self->manage_subscription_();
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
}

void WiimEvents::manage_subscription_() {
  if (!network::is_connected()) {
    std::lock_guard<std::mutex> lock(this->mutex_);
    this->sid_.clear();
    return;
  }
  std::string sid;
  uint32_t since;
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    sid = this->sid_;
    since = millis() - this->subscribed_at_;
  }
  // Renew at 60% of the timeout, so one failed attempt still leaves time to retry
  if (!sid.empty() && since < this->timeout_s_ * 600UL)
    return;
  if (!sid.empty() && this->subscribe_(true))
    return;
  this->subscribe_(false);
}

bool WiimEvents::subscribe_(bool renew) {
  std::string sid;
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    sid = this->sid_;
  }
  std::string req = "SUBSCRIBE " + this->path_ + " HTTP/1.1\r\n";
  req += "HOST: " + this->host_ + ":" + std::to_string((unsigned) this->port_) + "\r\n";
  if (renew) {
    req += "SID: " + sid + "\r\n";
  } else {
    std::string ip = this->local_ip_();
    if (ip.empty()) {
      this->set_error_("could not determine own IP address (no free socket?)");
      return false;
    }
    req += "CALLBACK: <http://" + ip + ":" + std::to_string((unsigned) this->callback_port_) + "/notify>\r\n";
    req += "NT: upnp:event\r\n";
  }
  req += "TIMEOUT: Second-" + std::to_string((unsigned) this->timeout_s_) + "\r\n";
  req += "Content-Length: 0\r\nConnection: close\r\n\r\n";

  int status = 0;
  std::string new_sid;
  if (!this->request_(req, status, new_sid) || status != 200) {
    if (renew) {
      this->set_error_("renewal failed (HTTP " + std::to_string(status) + "), subscribing again");
    } else {
      this->set_error_("subscription failed (HTTP " + std::to_string(status) + "), will retry");
    }
    std::lock_guard<std::mutex> lock(this->mutex_);
    this->sid_.clear();
    return false;
  }

  this->set_error_("");
  std::lock_guard<std::mutex> lock(this->mutex_);
  if (!renew)
    this->sid_ = new_sid;
  this->subscribed_at_ = millis();
  if (renew) {
    ESP_LOGD(TAG, "Subscription renewed");
  } else {
    ESP_LOGI(TAG, "Subscribed to WiiM events (SID %s)", new_sid.c_str());
  }
  return true;
}

bool WiimEvents::request_(const std::string &request, int &status, std::string &sid) {
  struct sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(this->port_);
  if (inet_pton(AF_INET, this->host_.c_str(), &addr.sin_addr) != 1) {
    ESP_LOGE(TAG, "host must be an IP address: %s", this->host_.c_str());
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

  std::string lower = resp;
  std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
  size_t p = lower.find("\r\nsid:");
  if (p != std::string::npos) {
    size_t start = p + 6;
    while (start < resp.size() && resp[start] == ' ')
      start++;
    size_t end = resp.find("\r\n", start);
    sid = resp.substr(start, end == std::string::npos ? std::string::npos : end - start);
  }
  return true;
}

std::string WiimEvents::local_ip_() {
  // The address the WiiM can reach us on: connect a UDP socket and read it back
  struct sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(9);
  if (inet_pton(AF_INET, this->host_.c_str(), &addr.sin_addr) != 1)
    return "";
  int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s < 0)
    return "";
  std::string ip;
  if (connect(s, (struct sockaddr *) &addr, sizeof(addr)) == 0) {
    struct sockaddr_in local {};
    socklen_t len = sizeof(local);
    if (getsockname(s, (struct sockaddr *) &local, &len) == 0) {
      char str[INET_ADDRSTRLEN];
      if (inet_ntop(AF_INET, &local.sin_addr, str, sizeof(str)))
        ip = str;
    }
  }
  close(s);
  return ip;
}

}  // namespace wiim_events
}  // namespace esphome
