#pragma once

#include "logger.h"

namespace PapyrusBridge
{
void init(Logger& logger);
bool tryRegister(const char* reason);
}
