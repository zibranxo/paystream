#pragma once

#include "common/Logger.hpp"
#include "db/PgPool.hpp"
#include "outbox/WebhookRepository.hpp"

#include <httplib.h>

namespace paystream::outbox {

class WebhookHandlers {
public:
    WebhookHandlers(WebhookRepository& repo, db::PgPool& pool, common::Logger& logger);

    void registerRoutes(httplib::Server& server);

private:
    WebhookRepository& repo_;
    db::PgPool& pool_;
    common::Logger& logger_;
};

} // namespace paystream::outbox
