# SPDX-License-Identifier: Apache-2.0
# Studio collaboration sessions (ADR-2607).
gamut_add_module(collab
    SOURCES src/merge.cpp src/protocol.cpp src/host.cpp src/client.cpp src/session.cpp
    DEPS GAMUT::Net GAMUT::Scene)
if(WIN32)
    target_link_libraries(gamut_collab PRIVATE ws2_32) # local_addresses()
endif()
