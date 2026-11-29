#pragma once

#include <ostream>
#include <string>

#include "vec/catalog/catalog.hpp"
#include "vec/sql/engine.hpp"

namespace vec::cli {

class CliRunner {
public:
    explicit CliRunner(catalog::Catalog& catalog)
        : catalog_(catalog), engine_(catalog_) {}

    /// Handles a single CLI line. Returns false if the session should exit (.quit / .exit).
    bool HandleLine(const std::string& raw, std::ostream& out);

    sql::QueryEngine& Engine() noexcept { return engine_; }
    const sql::QueryEngine& Engine() const noexcept { return engine_; }

    static void PrintHelp(std::ostream& out);

private:
    catalog::Catalog& catalog_;
    sql::QueryEngine engine_;
};

}  // namespace vec::cli
