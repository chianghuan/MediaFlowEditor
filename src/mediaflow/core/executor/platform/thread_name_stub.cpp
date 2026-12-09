#include "../thread_name.hpp"

namespace mediaflow::core::detail {

void set_current_thread_name(std::string_view name) noexcept {
  (void)name;
}

}  // namespace mediaflow::core::detail
