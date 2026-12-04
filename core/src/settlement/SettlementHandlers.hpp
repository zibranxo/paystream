#pragma once

#include "common/Logger.hpp"
#include "settlement/SettlementService.hpp"

#include <httplib.h>

namespace paystream::settlement {

class SettlementHandlers {
public:
    SettlementHandlers(SettlementService& service, common::Logger& logger);

    void registerRoutes(httplib::Server& server);

private:
    SettlementService& service_;
    common::Logger& logger_;
};

} // namespace paystream::settlement
