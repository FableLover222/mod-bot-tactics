if(TARGET modules)
  target_include_directories(modules PRIVATE ${CMAKE_CURRENT_LIST_DIR}/src)
  set(_PB_SRC "${CMAKE_CURRENT_LIST_DIR}/../mod-playerbots/src")
  set(_AR_SRC "${CMAKE_CURRENT_LIST_DIR}/../mod-arena-roster/src")
  if(EXISTS "${_PB_SRC}")
    target_include_directories(modules PRIVATE
      ${_PB_SRC}
      ${_PB_SRC}/Bot
      ${_PB_SRC}/Bot/Factory
      ${_PB_SRC}/Script
      ${_PB_SRC}/Ai/Base)
    message(STATUS "[mod-bot-tactics] mod-playerbots headers on include path")
  else()
    message(WARNING "[mod-bot-tactics] mod-playerbots not found; build will fail")
  endif()
  if(EXISTS "${_AR_SRC}")
    target_include_directories(modules PRIVATE ${_AR_SRC})
  else()
    message(WARNING "[mod-bot-tactics] mod-arena-roster not found; bench gearing will fail to build")
  endif()
endif()
