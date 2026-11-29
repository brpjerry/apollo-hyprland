/**
 * @file tests/unit/platform/linux/test_graphics.cpp
 * @brief Tests for opening EGL displays and loading glad's EGL functions for them.
 */
#ifdef __linux__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <atomic>
  #include <mutex>
  #include <thread>
  #include <vector>

  // local includes
  #include "src/platform/linux/graphics.h"

namespace {
  int first_display {};  ///< Opaque handle of one display; the injected loader never dereferences it.
  int second_display {};  ///< Opaque handle of another display.
}  // namespace

// Bugs caught: 0, False positives: 0
TEST(EglLoaderTest, OnceEverythingIsLoadedOtherDisplaysAndThreadsDontLoadAgain) {
  std::atomic<int> loads {0};
  std::atomic<bool> complete {false};
  egl::egl_loader_t loader {
    [&](EGLDisplay) {
      ++loads;
      complete = true;
      return 1;
    },
    [&] {
      return complete.load();
    }
  };

  // Capture and the encoder's converter open their displays on different threads: a load would rewrite the
  // process-wide pointers the other one is calling through.
  std::vector<std::thread> threads;
  for (int x = 0; x < 8; ++x) {
    threads.emplace_back([&loader] {
      const auto lock = loader.lock();
      EXPECT_TRUE(loader.ensure_loaded(&first_display, lock));
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
  // Another display (the encoder's GPU) doesn't load again either.
  const auto lock = loader.lock();
  EXPECT_TRUE(loader.ensure_loaded(&second_display, lock));
  EXPECT_EQ(loads.load(), 1);
}

// Bugs caught: 0, False positives: 0
TEST(EglLoaderTest, ADisplayMissingFunctionsDoesNotStopTheNextFromLoadingThem) {
  // An EGL 1.4 display loads no eglCreateImage(); a later EGL 1.5 display must still load it.
  std::vector<EGLDisplay> loaded_for;
  bool complete = false;
  egl::egl_loader_t loader {
    [&](EGLDisplay display) {
      loaded_for.push_back(display);
      complete = display == &second_display;
      return 1;
    },
    [&] {
      return complete;
    }
  };

  {
    const auto lock = loader.lock();
    EXPECT_TRUE(loader.ensure_loaded(&first_display, lock));
  }
  {
    const auto lock = loader.lock();
    EXPECT_TRUE(loader.ensure_loaded(&second_display, lock));
  }
  {
    const auto lock = loader.lock();
    EXPECT_TRUE(loader.ensure_loaded(&first_display, lock));
  }
  EXPECT_EQ(loaded_for, (std::vector<EGLDisplay> {&first_display, &second_display}));
}

// Bugs caught: 0, False positives: 0
TEST(EglLoaderTest, LoadsOnlyWithTheLockHeldAndRetriesAFailure) {
  int loads = 0;
  egl::egl_loader_t loader {
    [&loads](EGLDisplay) {
      return ++loads > 1 ? 1 : 0;
    },
    [&loads] {
      return loads > 1;
    }
  };

  std::unique_lock<std::mutex> not_held;
  EXPECT_FALSE(loader.ensure_loaded(&first_display, not_held));
  EXPECT_EQ(loads, 0);

  const auto lock = loader.lock();
  EXPECT_FALSE(loader.ensure_loaded(&first_display, lock));
  EXPECT_TRUE(loader.ensure_loaded(&first_display, lock));
  EXPECT_TRUE(loader.ensure_loaded(&second_display, lock));
  EXPECT_EQ(loads, 2);
}
#endif
