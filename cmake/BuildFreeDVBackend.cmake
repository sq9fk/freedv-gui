include(FetchContent)

FetchContent_Declare(
    freedv_backend
    GIT_REPOSITORY https://github.com/freedv/freedv-backend
    # Fork-only, temporary: v2.0-dev after 2d47a7d8 turns on format checks for
    # the log functions, and v3.0-dev doesn't build with them yet.
    GIT_TAG 2d47a7d883363d29c015600291a7ce1dd06208a8
)

FetchContent_MakeAvailable(freedv_backend)

# rade_BINARY_DIR is set in freedv_backend but it doesn't propagate upward
# when using FetchContent. Need to reset it here so that macOS .app generation
# works properly.
set(rade_BINARY_DIR ${freedv_backend_BINARY_DIR}/rade_build)
