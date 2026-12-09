include(FetchContent)

FetchContent_Declare(
    freedv_backend
    GIT_REPOSITORY https://github.com/freedv/freedv-backend
    # Fork-only test build: pinned to the radev2-dev head of 2026-12-09, with
    # the silence after the EOO taken from FDV_EOO_SILENCE_MS.
    GIT_TAG e78628c533793530e76e2ab2cb67aacbd03d14c2
    PATCH_COMMAND sh -c "git apply --reverse --check '${CMAKE_CURRENT_LIST_DIR}/patches/eoo-silence-env.patch' 2>/dev/null || git apply '${CMAKE_CURRENT_LIST_DIR}/patches/eoo-silence-env.patch'"
)

FetchContent_MakeAvailable(freedv_backend)

# rade_BINARY_DIR is set in freedv_backend but it doesn't propagate upward
# when using FetchContent. Need to reset it here so that macOS .app generation
# works properly.
set(rade_BINARY_DIR ${freedv_backend_BINARY_DIR}/rade_build)
