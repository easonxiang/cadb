/* SPDX-License-Identifier: MIT */
#include "cadb_sample.h"

#include <array>
#include <iostream>

int main()
{
    std::array<char, 256> model{};
    const auto result =
        cadb_sample_query_model("192.168.1.80", 5555, model.data(), model.size());
    if (result != 0) {
        std::cerr << "cadb error: " << result << '\n';
        return 1;
    }
    std::cout << model.data() << '\n';
    return 0;
}
