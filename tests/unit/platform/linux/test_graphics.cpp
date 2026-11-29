/**
 * @file tests/unit/platform/linux/test_graphics.cpp
 * @brief Tests for loading glad's EGL table once and resolving the EGL functions dma-buf import uses.
 */
#ifdef __linux__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <atomic>
  #include <map>
  #include <mutex>
  #include <string>
  #include <thread>
  #include <vector>

  // local includes
  #include "src/platform/linux/graphics.h"

namespace {
  EGLImage fake_create_image(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLAttrib *) {
    return EGL_NO_IMAGE;
  }

  EGLBoolean fake_destroy_image(EGLDisplay, EGLImage) {
    return EGL_TRUE;
  }

  EGLBoolean fake_query_formats(EGLDisplay, EGLint, EGLint *, EGLint *) {
    return EGL_TRUE;
  }

  EGLBoolean fake_query_modifiers(EGLDisplay, EGLint, EGLint, EGLuint64KHR *, EGLBoolean *, EGLint *) {
    return EGL_TRUE;
  }

  /**
   * @brief eglGetProcAddress() stand-in that knows some entry points.
   *
   * @param known Names it finds.
   * @return Lookup function.
   */
  std::function<void *(const char *)> lookup(std::map<std::string, void *> known) {
    return [known = std::move(known)](const char *name) -> void * {
      auto it = known.find(name);
      return it == known.end() ? nullptr : it->second;
    };
  }

  const std::map<std::string, void *> all_functions {
    {"eglCreateImage", reinterpret_cast<void *>(&fake_create_image)},
    {"eglDestroyImage", reinterpret_cast<void *>(&fake_destroy_image)},
    {"eglQueryDmaBufFormatsEXT", reinterpret_cast<void *>(&fake_query_formats)},
    {"eglQueryDmaBufModifiersEXT", reinterpret_cast<void *>(&fake_query_modifiers)},
  };

  int first_display {};  ///< Opaque display handle; the injected loaders never dereference it.
  int second_display {};  ///< Another display handle.
}  // namespace

// Bugs caught: 0, False positives: 0
TEST(EglTableLoaderTest, LoadsOnceThenNeverAgainForAnyDisplayOrThread) {
  std::atomic<int> loads {0};
  egl::egl_table_loader_t loader {[&loads](EGLDisplay) {
    ++loads;
    return 1;
  }};

  // Capture and the encoder's converter open displays on different threads: only one may write the table.
  std::vector<std::thread> threads;
  for (int x = 0; x < 8; ++x) {
    threads.emplace_back([&loader] {
      const auto lock = loader.lock_until_loaded();
      EXPECT_TRUE(loader.ensure_loaded(&first_display, lock));
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  // Afterwards the table never changes: another display (the encoder's GPU) neither loads nor takes the lock.
  const auto lock = loader.lock_until_loaded();
  EXPECT_FALSE(lock.owns_lock());
  EXPECT_TRUE(loader.ensure_loaded(&second_display, lock));
  EXPECT_EQ(loads.load(), 1);
}

// Bugs caught: 0, False positives: 0
TEST(EglTableLoaderTest, KeepsTheLockAndRetriesUntilALoadSucceeds) {
  int loads = 0;
  egl::egl_table_loader_t loader {[&loads](EGLDisplay) {
    return ++loads > 1 ? 1 : 0;
  }};

  {
    const auto lock = loader.lock_until_loaded();
    EXPECT_TRUE(lock.owns_lock());
    EXPECT_FALSE(loader.ensure_loaded(&first_display, lock));
  }
  {
    // Not loaded yet: the next display is opened under the lock again.
    const auto lock = loader.lock_until_loaded();
    EXPECT_TRUE(lock.owns_lock());
    EXPECT_TRUE(loader.ensure_loaded(&second_display, lock));
  }
  // Without the lock, an unloaded table is never written.
  egl::egl_table_loader_t other {[&loads](EGLDisplay) {
    ++loads;
    return 1;
  }};
  std::unique_lock<std::mutex> not_held;
  EXPECT_FALSE(other.ensure_loaded(&first_display, not_held));
  EXPECT_EQ(loads, 2);
}

// Bugs caught: 0, False positives: 0
TEST(EglDmabufFunctionsTest, ResolvesEveryEntryPointByName) {
  const auto functions = egl::resolve_dmabuf_functions(lookup(all_functions));
  EXPECT_EQ(functions.create_image, &fake_create_image);
  EXPECT_EQ(functions.destroy_image, &fake_destroy_image);
  EXPECT_EQ(functions.query_formats, &fake_query_formats);
  EXPECT_EQ(functions.query_modifiers, &fake_query_modifiers);
  EXPECT_TRUE(functions.complete());
}

// Bugs caught: 0, False positives: 0
TEST(EglDmabufFunctionsTest, AMissingEntryPointMakesTheSetIncomplete) {
  // make_display() then rejects displays up front, instead of every import failing and capture reopening the display.
  for (const auto &[missing, unused] : all_functions) {
    auto some = all_functions;
    some.erase(missing);
    EXPECT_FALSE(egl::resolve_dmabuf_functions(lookup(some)).complete()) << missing;
  }
  EXPECT_FALSE(egl::resolve_dmabuf_functions(lookup({})).complete());
}
#endif
