// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app_info.hpp"

#include <charconv>
#include <string_view>
#include <system_error>

#include "cm_packet.hpp"
#include "proto.hpp"
#include "retry.hpp"

namespace pxsteamdl::detail {
namespace {

// CMsgClientPICSProductInfoRequest/Response and their nested AppInfo messages.
constexpr std::uint32_t kRequestApps = 2;
constexpr std::uint32_t kSingleResponse = 7;
constexpr std::uint32_t kResponseApps = 1;
constexpr std::uint32_t kAppId = 1;
constexpr std::uint32_t kBuffer = 5;

// The PICS app buffer is text KeyValues. Only read appinfo/depots/workshopdepot, skipping unrelated
// sections and quoted values (which may themselves contain braces or escaped quotes).
std::uint32_t ParseWorkshopDepot(std::string_view text) {
  std::size_t depth = 0;
  bool app_info = false;
  bool depots = false;
  std::string_view key;
  bool have_key = false;
  while (!text.empty()) {
    const auto start = text.find_first_not_of(" \t\r\n");
    if (start == text.npos) break;
    text.remove_prefix(start);
    const char token = text.front();
    text.remove_prefix(1);
    if (token == '{' && have_key) {
      if (depth == 0) app_info = key == "appinfo";
      if (depth == 1) depots = key == "depots";
      ++depth;
      have_key = false;
    } else if (token == '}' && depth && !have_key) {
      --depth;
    } else if (token == '"') {
      std::size_t end = 0;
      while (end < text.size() && text[end] != '"') end += text[end] == '\\' ? 2 : 1;
      if (end >= text.size()) break;
      auto value = text.substr(0, end);
      text.remove_prefix(end + 1);
      if (!have_key) {
        key = value;
      } else if (depth == 2 && app_info && depots && key == "workshopdepot") {
        std::uint32_t depot = 0;
        const auto* last = value.data() + value.size();
        auto [ptr, ec] = std::from_chars(value.data(), last, depot);
        return ec == std::errc{} && ptr == last ? depot : 0;
      }
      have_key = !have_key;
    } else {
      break;
    }
  }
  return 0;
}

}  // namespace

std::uint32_t WorkshopDepot(Session& session, std::uint32_t app_id, const std::stop_token& stop) {
  Bytes request = Concat({EncodeBytes(kRequestApps, EncodeUint(kAppId, app_id)), EncodeUint(kSingleResponse, 1)});
  Bytes reply = Retry(stop, [&] { return session.request(emsg::kClientPicsProductInfoRequest, request); });
  ProtoReader reader(reply);
  while (auto field = reader.next()) {
    if (!field->is(kResponseApps, WireType::kLengthDelimited)) continue;
    ProtoReader app(field->bytes);
    ByteSpan buffer;
    std::uint64_t id = 0;
    while (auto part = app.next()) {
      if (part->is(kAppId, WireType::kVarint)) id = part->integer;
      if (part->is(kBuffer, WireType::kLengthDelimited)) buffer = part->bytes;
    }
    if (id == app_id && !buffer.empty()) {
      const std::string_view text(reinterpret_cast<const char*>(buffer.data()), buffer.size());
      if (auto depot = ParseWorkshopDepot(text)) return depot;
    }
  }
  return app_id;
}

}  // namespace pxsteamdl::detail
