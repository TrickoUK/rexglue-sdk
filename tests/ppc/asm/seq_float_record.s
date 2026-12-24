# A float record form replaces the CR1 of an earlier compare. No exception is raised here, so it is 0.
test_seq_float_record_fabs:
  #_ REGISTER_IN r4 5
  #_ REGISTER_IN f1 -1.0
  cmpwi cr1, r4, 7
  fabs. f1, f1
  mfcr r12
  blr
  #_ REGISTER_OUT r4 5
  #_ REGISTER_OUT f1 1.0
  #_ REGISTER_OUT r12 0x00000000
