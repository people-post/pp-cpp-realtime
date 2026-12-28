# The lab's node (tools/lab/README.md). Built with PP_REALTIME_BUILD_LAB; the lab's container runs it in network
# namespaces.
add_executable(pp-realtime-lab-node LabNode.cpp LabControl.cpp LabLive.cpp LabAudio.cpp)
target_include_directories(pp-realtime-lab-node PRIVATE ${PP_REALTIME_ROOT}/modules)
target_link_libraries(pp-realtime-lab-node PRIVATE pp_calls_hub pp_calls_testing pp_live_testing pp_media_testing pp_core_base)
pp_realtime_apply_warnings(pp-realtime-lab-node)
