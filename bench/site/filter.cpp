// Same predicate and output as filter.iron. On-Demand can skip unused fields.
#include "simdjson.h"
#include <cstdio>

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    simdjson::ondemand::parser parser;
    auto text = simdjson::padded_string::load(argv[1]).value();
    auto rows = parser.iterate(text);
    for (auto row : rows.get_array()) {
        if (row["active"].get_bool().value() && row["score"].get_double().value() >= 0.9) {
            auto email = row["email"].get_string().value();
            std::printf("%.*s\n", static_cast<int>(email.size()), email.data());
        }
    }
}
