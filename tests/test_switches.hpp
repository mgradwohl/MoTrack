#pragma once

#include "local_media_path.hpp"
#include "protected_originals.hpp"

namespace motrack::test
{

/// The switches for tests are global. So only these classes set them inside a test: they reset them also after an exception,
/// which would otherwise make all later tests of the program fail.

/// No file has an identity or a stamp while it exists, as on some network drives.
class [[nodiscard]] HiddenFileIdentities
{
  public:
    explicit HiddenFileIdentities(bool hide = true) noexcept
    {
        detail::hideFileIdentities(hide);
    }
    ~HiddenFileIdentities()
    {
        detail::hideFileIdentities(false);
    }
    HiddenFileIdentities(const HiddenFileIdentities&) = delete;
    HiddenFileIdentities& operator=(const HiddenFileIdentities&) = delete;
    HiddenFileIdentities(HiddenFileIdentities&&) = delete;
    HiddenFileIdentities& operator=(HiddenFileIdentities&&) = delete;
};

/// `observer` is told each step of the protection while this exists.
class [[nodiscard]] ObservedProtection
{
  public:
    explicit ObservedProtection(detail::ProtectionObserver observer) noexcept
    {
        detail::setProtectionObserver(observer);
    }
    ~ObservedProtection()
    {
        detail::setProtectionObserver(nullptr);
    }
    ObservedProtection(const ObservedProtection&) = delete;
    ObservedProtection& operator=(const ObservedProtection&) = delete;
    ObservedProtection(ObservedProtection&&) = delete;
    ObservedProtection& operator=(ObservedProtection&&) = delete;
};

} // namespace motrack::test
