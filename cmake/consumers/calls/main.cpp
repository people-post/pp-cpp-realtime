#include "calls/hub/CallStack.h"

#include <cstdio>
#include <memory>

// Links the whole call stack; it is built only when asked, since it wants a host's ports and runtime.
int main(int argc, char** /*argv*/) {
  std::unique_ptr<pp::calls::CallStack> stack;
  if (argc > 1) {
    stack = std::make_unique<pp::calls::CallStack>();
  }
  std::printf("calls: %s\n", stack ? "a call stack" : "linked");
  return 0;
}
