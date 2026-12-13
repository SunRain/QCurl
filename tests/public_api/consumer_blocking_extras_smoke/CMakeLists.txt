cmake_minimum_required(VERSION 3.21)
project(qcurl_public_api_consumer_blocking_extras_smoke LANGUAGES CXX)

add_compile_definitions(QT_NO_KEYWORDS)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(QCURL_STAGE_PREFIX "" CACHE PATH "Staged QCurl install prefix")

find_package(Qt6 REQUIRED COMPONENTS Core Network)
find_package(QCurl 2.4.0 CONFIG REQUIRED COMPONENTS BlockingExtras
    PATHS "${QCURL_STAGE_PREFIX}"
    NO_DEFAULT_PATH
)

add_executable(qcurl_public_api_consumer_blocking_extras_smoke main.cpp value_semantics_probe.cpp)
target_link_libraries(qcurl_public_api_consumer_blocking_extras_smoke
    PRIVATE
        QCurl::BlockingExtras
        Qt6::Core
        Qt6::Network
)
