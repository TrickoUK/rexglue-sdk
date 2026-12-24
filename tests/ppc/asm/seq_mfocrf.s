test_mfocrf_field_0_leaves_the_high_word_clear:
  #_ REGISTER_IN r4 0xffffffffffffffff
  #_ REGISTER_IN r3 0xffffffffffffffff
  cmpwi cr0, r4, 0
  mfocrf r3, 0x80
  blr
  #_ REGISTER_OUT r3 0x0000000080000000
  #_ REGISTER_OUT r4 0xffffffffffffffff
