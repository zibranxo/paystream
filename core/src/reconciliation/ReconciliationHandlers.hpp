#pragma once

#include "common/Logger.hpp"
#include "reconciliation/ReconciliationService.hpp"

#include <httplib.h>

namespace paystream::reconciliation {

class ReconciliationHandlers {
public:
    ReconciliationHandlers(ReconciliationService& service, common::Logger& logger);

    void registerRoutes(httplib::Server& server);

private:
    ReconciliationService& service_;
    common::Logger& logger_;
};

} // namespace paystream::reconciliation
