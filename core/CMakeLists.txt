cmake_minimum_required(VERSION 3.20)
project(paystream_core LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

set(CORE_SOURCES
    src/common/Config.cpp
    src/common/Logger.cpp
    src/common/UuidV7.cpp
    src/common/TraceContext.cpp
    src/common/MetricsRegistry.cpp
    src/db/PgPool.cpp
    src/db/DbTransaction.cpp
    src/db/MigrationRunner.cpp
    src/domain/MoneyMath.cpp
    src/domain/PaymentStatus.cpp
    src/domain/PaymentStateMachine.cpp
    src/domain/KeysetCursor.cpp
    src/ledger/LedgerService.cpp
    src/ledger/LedgerRepository.cpp
    src/acquirer/Bulkhead.cpp
    src/acquirer/CircuitBreaker.cpp
    src/acquirer/AcquirerClient.cpp
    src/idempotency/IdempotencyRepository.cpp
    src/outbox/OutboxRepository.cpp
    src/outbox/HmacSigner.cpp
    src/outbox/SsrfGuard.cpp
    src/outbox/WebhookRepository.cpp
    src/outbox/WebhookHandlers.cpp
    src/payment/PaymentRepository.cpp
    src/payment/PaymentService.cpp
    src/payment/PaymentHandlers.cpp
    src/settlement/SettlementService.cpp
    src/settlement/SettlementHandlers.cpp
    src/reconciliation/CsvParser.cpp
    src/reconciliation/ReconciliationService.cpp
    src/reconciliation/ReconciliationHandlers.cpp
    src/worker/PendingAcquirerInquiryJob.cpp
    src/worker/OutboxRelayJob.cpp
    src/worker/WebhookDispatcherJob.cpp
    src/worker/LedgerBalanceAuditJob.cpp
    src/worker/AuthExpirationJob.cpp
    src/worker/WorkerHost.cpp
)

add_library(paystream_core_lib STATIC ${CORE_SOURCES})

target_include_directories(paystream_core_lib
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_include_directories(paystream_core_lib SYSTEM
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)

target_compile_definitions(paystream_core_lib
    PUBLIC
        CPPHTTPLIB_OPENSSL_SUPPORT
        CPPHTTPLIB_THREAD_POOL_COUNT=64
        CPPHTTPLIB_LISTEN_BACKLOG=511
)

if(WIN32)
    set(PG17_ROOT "C:/Program Files/PostgreSQL/17" CACHE PATH "PostgreSQL 17 root directory")
    target_compile_definitions(paystream_core_lib
        PUBLIC
            _WIN32_WINNT=0x0A00
            WIN32_LEAN_AND_MEAN
            NOMINMAX
    )
    if(EXISTS "${PG17_ROOT}/include/libpq-fe.h")
        target_include_directories(paystream_core_lib SYSTEM
            PUBLIC
                "${PG17_ROOT}/include"
        )
        target_link_libraries(paystream_core_lib
            PUBLIC
                "${PG17_ROOT}/lib/libpq.lib"
                "${PG17_ROOT}/lib/libcrypto.lib"
                "${PG17_ROOT}/lib/libssl.lib"
                ws2_32
                crypt32
                bcrypt
        )
    else()
        find_package(PostgreSQL REQUIRED)
        find_package(OpenSSL REQUIRED)
        target_include_directories(paystream_core_lib SYSTEM
            PUBLIC
                ${PostgreSQL_INCLUDE_DIRS}
        )
        target_link_libraries(paystream_core_lib
            PUBLIC
                ${PostgreSQL_LIBRARIES}
                OpenSSL::SSL
                OpenSSL::Crypto
                ws2_32
                crypt32
                bcrypt
        )
    endif()
else()
    find_package(PostgreSQL REQUIRED)
    find_package(OpenSSL REQUIRED)
    find_package(Threads REQUIRED)
    target_include_directories(paystream_core_lib SYSTEM
        PUBLIC
            ${PostgreSQL_INCLUDE_DIRS}
    )
    target_link_libraries(paystream_core_lib
        PUBLIC
            ${PostgreSQL_LIBRARIES}
            OpenSSL::SSL
            OpenSSL::Crypto
            Threads::Threads
    )
endif()

function(paystream_copy_runtime_dlls target_name)
    if(WIN32 AND EXISTS "${PG17_ROOT}/bin/libpq.dll")
        add_custom_command(TARGET ${target_name} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${PG17_ROOT}/bin/libpq.dll"
                "${PG17_ROOT}/bin/libcrypto-3-x64.dll"
                "${PG17_ROOT}/bin/libssl-3-x64.dll"
                "$<TARGET_FILE_DIR:${target_name}>"
            COMMENT "Copying PostgreSQL 17 and OpenSSL 3 runtime DLLs for ${target_name}"
        )
    endif()
endfunction()

add_executable(paystream_core src/main.cpp)
target_link_libraries(paystream_core PRIVATE paystream_core_lib)
paystream_copy_runtime_dlls(paystream_core)

add_executable(paystream_core_unit_tests tests/unit_tests.cpp)
target_link_libraries(paystream_core_unit_tests PRIVATE paystream_core_lib)
paystream_copy_runtime_dlls(paystream_core_unit_tests)

add_executable(paystream_core_integration_tests tests/integration_phase1_2_tests.cpp)
target_link_libraries(paystream_core_integration_tests PRIVATE paystream_core_lib)
paystream_copy_runtime_dlls(paystream_core_integration_tests)

add_executable(paystream_core_integration_phase3_6_tests tests/integration_phase3_6_tests.cpp)
target_link_libraries(paystream_core_integration_phase3_6_tests PRIVATE paystream_core_lib)
paystream_copy_runtime_dlls(paystream_core_integration_phase3_6_tests)

enable_testing()
add_test(NAME paystream_core_unit_tests COMMAND paystream_core_unit_tests)
add_test(
    NAME paystream_core_integration_tests
    COMMAND paystream_core_integration_tests
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/.."
)
add_test(
    NAME paystream_core_integration_phase3_6_tests
    COMMAND paystream_core_integration_phase3_6_tests
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/.."
)
