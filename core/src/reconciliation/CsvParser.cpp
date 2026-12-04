#include "reconciliation/CsvParser.hpp"

#include <algorithm>
#include <cctype>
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

int64_t parseStrictInt64(const std::string& field, const char* colName) {
    if (field.empty()) {
        throw std::runtime_error(std::string("Empty integer field in CSV column ") + colName);
    }
    size_t start = (field[0] == '-' || field[0] == '+') ? 1 : 0;
    if (start >= field.size()) {
        throw std::runtime_error(std::string("Invalid integer field in CSV column ") + colName);
    }
    for (size_t i = start; i < field.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(field[i]))) {
            throw std::runtime_error(std::string("Invalid integer field in CSV column ") + colName);
        }
    }
    size_t idx = 0;
    int64_t val = std::stoll(field, &idx);
    if (idx != field.size()) {
        throw std::runtime_error(std::string("Trailing characters in CSV column ") + colName);
    }
    return val;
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
        if (line.empty() || std::all_of(line.begin(), line.end(), [](unsigned char c) { return std::isspace(c) != 0; })) {
            continue;
        }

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
        row.amount_minor = parseStrictInt64(fields[2], "amount_minor");
        row.currency = fields[3];
        row.fee_minor = parseStrictInt64(fields[4], "fee_minor");
        row.settled_at = fields[5];
        row.settled_date = (row.settled_at.size() >= 10) ? row.settled_at.substr(0, 10) : "";
        rows.push_back(std::move(row));
    }

    return rows;
}

int64_t parseStrictInt64(const std::string& field, const char* colName) {
    if (field.empty()) {
        throw std::runtime_error(std::string("Empty integer field in CSV column ") + colName);
    }
    size_t start = (field[0] == '-' || field[0] == '+') ? 1 : 0;
    if (start >= field.size()) {
        throw std::runtime_error(std::string("Invalid integer field in CSV column ") + colName);
    }
    for (size_t i = start; i < field.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(field[i]))) {
            throw std::runtime_error(std::string("Invalid integer field in CSV column ") + colName);
        }
    }
    size_t idx = 0;
    int64_t val = std::stoll(field, &idx);
    if (idx != field.size()) {
        throw std::runtime_error(std::string("Trailing characters in CSV column ") + colName);
    }
    return val;
}

} // namespace paystream::reconciliation
