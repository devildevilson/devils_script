#include "devils_script/system.h"
#include <string_view>
double pure(double a) { return a; }
double textual(std::string_view a) { return double(a.size()); }   // no column form
void register_math(devils_script::system& sys) {
#ifdef NEGATIVE
  sys.register_batch_function<&textual>("f");
#else
  sys.register_batch_function<&pure>("f");
#endif
}
