// Copyright 2019-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <catch2/catch_test_macros.hpp>
#include "common/vector_math.h"

TEST_CASE("vector_math dot", "[common]") {

    using namespace Common;

    const Vec4f iota_vec = {1.0f, 2.0f, 3.0f, 4.0f};
    const Vec4f one = Vec4f::AssignToAll(1.0f);
    const Vec4f zero = Vec4f::AssignToAll(0.0f);

    REQUIRE(Common::Dot(iota_vec, iota_vec) == 30.0f);
    REQUIRE(Common::Dot(iota_vec, one) == 10.0f);
    REQUIRE(Common::Dot(one, one) == 4.0f);
    REQUIRE(Common::Dot(one, zero) == 0.0f);
    REQUIRE(Common::Dot(zero, zero) == 0.0f);
}
