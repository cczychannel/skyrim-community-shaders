add_executable(StockingBake StockingBake.cpp)

target_compile_features(StockingBake PRIVATE cxx_std_20)
target_compile_options(StockingBake PRIVATE /utf-8)
target_compile_definitions(StockingBake PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(
    StockingBake
    PRIVATE
        Microsoft::DirectXTex
        nlohmann_json::nlohmann_json
        d3d11
        windowscodecs
        ole32
        bcrypt
)

set_target_properties(
    StockingBake
    PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools/StockingBake"
)

add_executable(StockingBakeGUI WIN32 StockingBakeGUI.cpp)

target_compile_features(StockingBakeGUI PRIVATE cxx_std_20)
target_compile_definitions(
    StockingBakeGUI
    PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE
)
target_compile_options(StockingBakeGUI PRIVATE /utf-8)
target_link_libraries(
    StockingBakeGUI
    PRIVATE
        nlohmann_json::nlohmann_json
        comctl32
        shell32
        ole32
        uuid
        user32
        gdi32
)

set_target_properties(
    StockingBakeGUI
    PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools/StockingBake"
)
