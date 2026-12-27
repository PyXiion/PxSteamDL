// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <stop_token>

#include "session.hpp"

namespace pxsteamdl::detail {

// Public Steam product info may name a separate Workshop depot. Otherwise the app ID is the depot ID.
std::uint32_t WorkshopDepot(Session& session, std::uint32_t app_id, const std::stop_token& stop);

}  // namespace pxsteamdl::detail
