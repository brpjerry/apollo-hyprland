/**
 * @file tests/unit/platform/linux/test_graphics.cpp
 * @brief Tests for loading the EGL functions once for all displays.
 */
#ifdef __linux__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <atomic>
  #include <thread>
  #include <vector>

  // local includes
  #include "src/platform/linux/graphics.h"

// Bugs caught: 0, False positives: 0
TEST(EglLoaderTest, LoadsOnceForEveryDisplayAndThread) {
  std::atomic<int> loads {0};
  egl::egl_loader_t loader {[&loads](EGLDisplay) {
    ++loads;
    return 1;
  }};

  // Capture and the encoder's converter open their displays on different threads: only the first may write the
  // process-wide function pointers, the others would race with calls through them.
  std::vector<std::thread> threads;
  for (int x = 0; x < 8; ++x) {
    threads.emplace_back([&loader] {
      EXPECT_TRUE(loader.ensure_loaded(EGL_NO_DISPLAY));
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
  EXPECT_TRUE(loader.ensure_loaded(EGL_NO_DISPLAY));
  EXPECT_EQ(loads.load(), 1);
}

// Bugs caught: 0, False positives: 0
TEST(EglLoaderTest, AFailedLoadIsTriedAgain) {
  int loads = 0;
  egl::egl_loader_t loader {[&loads](EGLDisplay) {
    return ++loads > 1 ? 1 : 0;
  }};
  EXPECT_FALSE(loader.ensure_loaded(EGL_NO_DISPLAY));
  EXPECT_TRUE(loader.ensure_loaded(EGL_NO_DISPLAY));
  EXPECT_TRUE(loader.ensure_loaded(EGL_NO_DISPLAY));
  EXPECT_EQ(loads, 2);
}
#endif
