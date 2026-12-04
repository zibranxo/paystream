#include "reconciliation/CsvParser.hpp"

#include <sstream>
#include <stdexcept>

namespace paystream::reconciliation {

namespace {

std::vector<std::string> parseCsvLine(const std::string& line) {
    std::vector<std::string> fields;
    std::string current;
    bool inQuotes = false;

    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (inQuotes) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    current.push_back('"');
                    ++i;
                } else {
                    inQuotes = false;
                }
            } else {
                current.push_back(c);
            }
        } else {
            if (c == '"') {
                inQuotes = true;
            } else if (c == ',') {
                fields.push_back(std::move(current));
                current.clear();
            } else {
                current.push_back(c);
            }
        }
    }
    fields.push_back(std::move(current));
    return fields;
}

} // namespace

std::vector<AcquirerCsvRow> CsvParser::parseSettlementCsv(const std::string& csvText) {
    std::vector<AcquirerCsvRow> rows;
    std::istringstream iss(csvText);
    std::string line;
    bool firstLine = true;

    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) continue;

        auto fields = parseCsvLine(line);
        if (firstLine) {
            firstLine = false;
            if (!fields.empty() && fields[0] == "acquirer_ref") {
                continue;
            }
        }

        if (fields.size() < 6) {
            throw std::runtime_error("Malformed settlement CSV row (expected 6 columns)");
        }

        AcquirerCsvRow row;
        row.acquirer_ref = fields[0];
        row.type = fields[1];
        row.amount_minor = std::stoll(fields[2]);
        row.currency = fields[3];
        row.fee_minor = std::stoll(fields[4]);
        row.settled_at = fields[5];
        row.settled_date = (row.settled_at.size() >= 10) ? row.settled_at.substr(0, 10) : "";
        rows.push_back(std::move(row));
    }

    return rows;
}

} // namespace paystream::reconciliation
