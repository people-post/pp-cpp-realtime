# Calls' own tests: the vocabulary, control codec, stores' ports (on its in-memory stores) and the pure hop / migration
# logic.
pp_realtime_add_folder_tests(
  pp_calls
  pp_calls_test
  LINK_LIBS pp_calls_testing)
pp_realtime_add_fuzz_target(call_control LINK pp_calls_testing)
