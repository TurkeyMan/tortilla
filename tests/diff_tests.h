#pragma once
#include <string>

namespace rap
{
class ui;
}

namespace tortilla::test
{
void run_diff_tests(rap::ui& ui, const std::string& scratch);
}
