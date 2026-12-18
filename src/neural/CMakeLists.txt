# src/neural/CMakeLists.txt - Neural execution component (Python-free header)

add_library(neurus_neural STATIC
	NeuralExecutor.hpp
	NeuralExecutor.cpp
)

target_include_directories(neurus_neural PUBLIC
	${CMAKE_CURRENT_SOURCE_DIR}
	${CMAKE_CURRENT_SOURCE_DIR}/..
	${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(neurus_neural PUBLIC
	neurus_script
	neurus_bridge_core
	neurus_render_api
)

if(TARGET neurus_bridge_cuda)
	target_link_libraries(neurus_neural PUBLIC neurus_bridge_cuda)
endif()

target_compile_features(neurus_neural PUBLIC cxx_std_20)
