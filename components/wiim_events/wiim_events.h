#pragma once

#include <atomic>
#include <mutex>
#include <string>

#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"

namespace esphome {
namespace wiim_events {

// Subscribes to the WiiM's UPnP RenderingControl events and reports volume and
// mute changes, whoever made them (AirPlay, the WiiM app, the bridge itself).
// - A tiny TCP server task receives the WiiM's NOTIFY messages.
// - A second task subscribes and re-subscribes before the subscription expires.
// - Values are handed to the main loop, where the triggers fire (thread safe).
class WiimEvents : public Component {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_CONNECTION; }

  void set_host(const std::string &host) { this->host_ = host; }
  void set_port(uint16_t port) { this->port_ = port; }
  void set_event_path(const std::string &path) { this->path_ = path; }
  void set_callback_port(uint16_t port) { this->callback_port_ = port; }
  void set_timeout(uint32_t seconds) { this->timeout_s_ = seconds; }

  void add_on_volume_callback(std::function<void(int)> &&cb) { this->volume_callbacks_.add(std::move(cb)); }
  void add_on_mute_callback(std::function<void(bool)> &&cb) { this->mute_callbacks_.add(std::move(cb)); }

 protected:
  static void server_task_(void *arg);
  static void subscription_task_(void *arg);
  void serve_();
  void manage_subscription_();
  bool subscribe_();
  void unsubscribe_(const std::string &sid);
  bool request_(const std::string &request_template, int &status, std::string &sid,
                std::string *local_ip = nullptr);
  void handle_body_(const std::string &body);
  void set_error_(const std::string &error);

  std::string host_;
  uint16_t port_{49152};
  std::string path_{"/upnp/event/rendercontrol1"};
  uint16_t callback_port_{8099};
  uint32_t timeout_s_{300};

  std::atomic<bool> server_ok_{false};
  std::atomic<uint32_t> connections_{0};

  std::mutex mutex_;  // guards everything below that both tasks touch
  std::string sid_;
  std::string callback_ip_;
  std::string last_error_;
  uint32_t subscribed_at_{0};
  uint32_t events_received_{0};
  bool has_volume_{false};
  bool has_mute_{false};
  int pending_volume_{-1};
  int pending_mute_{-1};

  // main loop only
  int last_volume_{-1};
  int last_mute_{-1};

  CallbackManager<void(int)> volume_callbacks_;
  CallbackManager<void(bool)> mute_callbacks_;
};

class VolumeTrigger : public Trigger<int> {
 public:
  explicit VolumeTrigger(WiimEvents *parent) {
    parent->add_on_volume_callback([this](int volume) { this->trigger(volume); });
  }
};

class MuteTrigger : public Trigger<bool> {
 public:
  explicit MuteTrigger(WiimEvents *parent) {
    parent->add_on_mute_callback([this](bool muted) { this->trigger(muted); });
  }
};

}  // namespace wiim_events
}  // namespace esphome
