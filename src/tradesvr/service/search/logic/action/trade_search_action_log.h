// Copyright 2026 atframework

#pragma once

#include "rpc/rpc_context.h"

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
#  define TRADE_SEARCH_ACTION_LOG FCTXLOGINFO
#else
#  define TRADE_SEARCH_ACTION_LOG FCTXLOGDEBUG
#endif
