/**
 * @file src/client_screens_policy.h
 * @brief Rules for additional screens of a paired client.
 * @details
 * A client with several screens streams each of them separately. Every additional
 * screen has its own certificate, registered over the authenticated connection
 * of the paired client instead of with a PIN:
 *
 * GET /screens/v1?index=1..7&cert=<hex PEM>&anchor=0..7&edge=<edge>&alignment=<alignment>
 *
 * The screen sits at `edge` of the screen `anchor`, where 0 is the client's main one.
 * It follows the permissions of the paired client and is removed along with it.
 */
#pragma once

#include <charconv>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace client_screens {
  inline constexpr int VERSION = 1;
  inline constexpr int MAX_ADDITIONAL = 7;
  inline constexpr std::size_t MAX_CERTIFICATE = 16 * 1024;

  struct request_t {
    int index;
    int anchor;
    std::string edge;
    std::string alignment;
  };

  inline std::optional<int> parse_index(std::string_view text, int minimum) {
    int value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc {} || end != text.data() + text.size() || value < minimum || value > MAX_ADDITIONAL) {
      return std::nullopt;
    }
    return value;
  }

  inline std::optional<request_t> parse(std::string_view index, std::string_view anchor, std::string_view edge, std::string_view alignment) {
    const auto parsed_index = parse_index(index, 1);
    const auto parsed_anchor = parse_index(anchor, 0);
    // Only earlier screens can be anchors, which rules out cycles.
    if (!parsed_index || !parsed_anchor || *parsed_anchor >= *parsed_index) {
      return std::nullopt;
    }
    if (edge != "left" && edge != "right" && edge != "above" && edge != "below") {
      return std::nullopt;
    }
    if (alignment != "start" && alignment != "center" && alignment != "end") {
      return std::nullopt;
    }
    return request_t {*parsed_index, *parsed_anchor, std::string {edge}, std::string {alignment}};
  }

  /**
   * @brief Placement in the format of remote_display_topology, keeping the user's choice of primary display.
   */
  inline nlohmann::json placement(const request_t &request, const std::string &anchor_uuid, const nlohmann::json &previous) {
    nlohmann::json result {
      {"anchor_kind", "client"},
      {"anchor_id", anchor_uuid},
      {"edge", request.edge},
      {"alignment", request.alignment},
      {"gap_px", 0},
    };
    if (previous.is_object() && previous.contains("primary") && previous["primary"].is_boolean()) {
      result["primary"] = previous["primary"];
    }
    return result;
  }
}  // namespace client_screens
