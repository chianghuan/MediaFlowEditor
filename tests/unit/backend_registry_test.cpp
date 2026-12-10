// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/error.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::Backend;
using mediaflow::core::BackendFactory;
using mediaflow::core::BackendKind;
using mediaflow::core::BackendRegistry;
using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;

class MockBackend final : public Backend {
 public:
  MockBackend(BackendKind kind, std::string name) : kind_(kind), name_(std::move(name)) {}

  BackendKind kind() const noexcept override { return kind_; }
  std::string_view name() const noexcept override { return name_; }

 private:
  BackendKind kind_;
  std::string name_;
};

BackendFactory make_factory(BackendKind kind, std::string name) {
  return [kind, name = std::move(name)]() -> Expected<std::unique_ptr<Backend>> {
    return Expected<std::unique_ptr<Backend>>(std::make_unique<MockBackend>(kind, name));
  };
}

}  // namespace

TEST(BackendRegistry, RegistersAndQueriesCapability) {
  BackendRegistry registry;
  EXPECT_FALSE(registry.supports(BackendKind::decoder, "vt"));

  EXPECT_TRUE(registry.register_backend(BackendKind::decoder, "vt", make_factory(BackendKind::decoder, "vt")).ok());
  EXPECT_TRUE(registry.supports(BackendKind::decoder, "vt"));
  EXPECT_FALSE(registry.supports(BackendKind::renderer, "vt"));

  Expected<std::unique_ptr<Backend>> created = registry.create(BackendKind::decoder, "vt");
  ASSERT_TRUE(created.has_value());
  EXPECT_EQ(created.value()->kind(), BackendKind::decoder);
  EXPECT_EQ(created.value()->name(), std::string_view("vt"));
}

TEST(BackendRegistry, UnregisteredCapabilityReturnsExplicitError) {
  BackendRegistry registry;

  Expected<std::unique_ptr<Backend>> missing = registry.create(BackendKind::encoder, "nvenc");
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(missing.error(), ErrorCode::not_registered);

  registry.register_backend(BackendKind::decoder, "vt", make_factory(BackendKind::decoder, "vt"));
  Expected<std::unique_ptr<Backend>> wrong_kind = registry.create(BackendKind::encoder, "vt");
  ASSERT_FALSE(wrong_kind.has_value());
  EXPECT_EQ(wrong_kind.error(), ErrorCode::not_registered);
}

TEST(BackendRegistry, DuplicateRegistrationKeepsOriginalFactory) {
  BackendRegistry registry;
  EXPECT_TRUE(registry.register_backend(BackendKind::renderer, "metal",
                                        make_factory(BackendKind::renderer, "metal")).ok());

  const mediaflow::core::Status duplicate =
      registry.register_backend(BackendKind::renderer, "metal",
                                make_factory(BackendKind::renderer, "replacement"));
  ASSERT_FALSE(duplicate.ok());
  EXPECT_EQ(duplicate.error(), ErrorCode::duplicate_registration);

  Expected<std::unique_ptr<Backend>> created = registry.create(BackendKind::renderer, "metal");
  ASSERT_TRUE(created.has_value());
  EXPECT_EQ(created.value()->name(), std::string_view("metal"));
}

TEST(BackendRegistry, RejectsInvalidRegistrationArguments) {
  BackendRegistry registry;
  EXPECT_EQ(registry.register_backend(BackendKind::decoder, "", make_factory(BackendKind::decoder, "x")).error(),
            ErrorCode::invalid_argument);
  EXPECT_EQ(registry.register_backend(BackendKind::decoder, "x", BackendFactory{}).error(),
            ErrorCode::invalid_argument);
  EXPECT_FALSE(registry.supports(BackendKind::decoder, "x"));
}

TEST(BackendRegistry, PropagatesFactoryFailureAndNullBackend) {
  BackendRegistry registry;
  EXPECT_TRUE(registry
                  .register_backend(BackendKind::decoder, "failing",
                                    []() -> Expected<std::unique_ptr<Backend>> {
                                      return ErrorCode::unsupported_format;
                                    })
                  .ok());
  Expected<std::unique_ptr<Backend>> failure = registry.create(BackendKind::decoder, "failing");
  ASSERT_FALSE(failure.has_value());
  EXPECT_EQ(failure.error(), ErrorCode::unsupported_format);

  EXPECT_TRUE(registry
                  .register_backend(BackendKind::decoder, "null",
                                    []() -> Expected<std::unique_ptr<Backend>> {
                                      return Expected<std::unique_ptr<Backend>>(
                                          std::unique_ptr<Backend>{});
                                    })
                  .ok());
  Expected<std::unique_ptr<Backend>> null_backend = registry.create(BackendKind::decoder, "null");
  ASSERT_FALSE(null_backend.has_value());
  EXPECT_EQ(null_backend.error(), ErrorCode::backend_creation_failed);
}

TEST(BackendRegistry, ListsAvailableCapabilitiesByKind) {
  BackendRegistry registry;
  registry.register_backend(BackendKind::decoder, "vt", make_factory(BackendKind::decoder, "vt"));
  registry.register_backend(BackendKind::decoder, "mediacodec",
                            make_factory(BackendKind::decoder, "mediacodec"));
  registry.register_backend(BackendKind::renderer, "metal",
                            make_factory(BackendKind::renderer, "metal"));

  const std::vector<mediaflow::core::BackendInfo> decoders =
      registry.available(BackendKind::decoder);
  ASSERT_EQ(decoders.size(), static_cast<std::size_t>(2));
  EXPECT_EQ(decoders[0].name, "mediacodec");
  EXPECT_EQ(decoders[1].name, "vt");
  EXPECT_TRUE(registry.available(BackendKind::encoder).empty());

  EXPECT_TRUE(registry.unregister_backend(BackendKind::decoder, "vt"));
  EXPECT_FALSE(registry.unregister_backend(BackendKind::decoder, "vt"));
  EXPECT_FALSE(registry.supports(BackendKind::decoder, "vt"));
  EXPECT_EQ(registry.available(BackendKind::decoder).size(), static_cast<std::size_t>(1));
}
