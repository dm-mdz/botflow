bf_add_unit_test(test_svc_push test_svc_push.c)
bf_add_unit_test(test_bf638_w1a_presence_epoch test_bf638_w1a_presence_epoch.c)
bf_add_unit_test(test_golden_presence_contract test_golden_presence_contract.c)
target_compile_definitions(
  test_golden_presence_contract
  PRIVATE
    BF_GOLDEN_PRESENCE_VECTORS_PATH="${CMAKE_SOURCE_DIR}/schema/golden/presence_status_vectors.json"
)
