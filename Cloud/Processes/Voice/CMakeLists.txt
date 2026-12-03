find_program(GO_EXECUTABLE NAMES go REQUIRED)
foreach(variable REMOTE_VOICE_HOST REMOTE_VOICE_PORT MOSQUITTO_HOST MOSQUITTO_PORT)
    if(NOT "$ENV{${variable}}" MATCHES "^[A-Za-z0-9.:-]+$")
        message(FATAL_ERROR "${variable} is missing or invalid")
    endif()
endforeach()
set(voice_host "$ENV{REMOTE_VOICE_HOST}:$ENV{REMOTE_VOICE_PORT}")
set(voice_broker "tcp://$ENV{MOSQUITTO_HOST}:$ENV{MOSQUITTO_PORT}")
add_custom_target(shs_cloud_voice ALL
    COMMAND "${CMAKE_COMMAND}" -E env CGO_ENABLED=0 GOOS=linux GOARCH=amd64
        "GOCACHE=${CMAKE_BINARY_DIR}/go-cache" "GOMODCACHE=${CMAKE_BINARY_DIR}/go-modcache"
        "${GO_EXECUTABLE}" build -ldflags "-X main.listenAddress=${voice_host} -X main.brokerAddress=${voice_broker}"
        -o "${CMAKE_BINARY_DIR}/shs_cloud_voice" .
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/bridge"
    BYPRODUCTS "${CMAKE_BINARY_DIR}/shs_cloud_voice" VERBATIM)
install(PROGRAMS "${CMAKE_BINARY_DIR}/shs_cloud_voice" DESTINATION bin)
