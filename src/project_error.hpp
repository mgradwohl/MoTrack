#pragma once

#include <stdexcept>

namespace motrack
{

class ProjectError : public std::runtime_error
{
  public:
    using std::runtime_error::runtime_error;
};

} // namespace motrack
