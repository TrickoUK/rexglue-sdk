# XER[OV] and XER[SO] from the OE forms, and mfxer. Titles run in 32-bit mode, so the add, subtract and negate OE
# forms judge overflow on the low 32 bits. SO is sticky: an OE form that does not overflow clears OV only.

test_mfxer_so_stays_in_low_word:
  #_ REGISTER_IN r4 0x00000000E0000000
  mtxer r4
  mfxer r3
  blr
  #_ REGISTER_OUT r3 0x00000000E0000000

test_addo_so_sticky:
  #_ REGISTER_IN r4 0x000000007FFFFFFF
  #_ REGISTER_IN r5 0x0000000000000001
  addo r3, r4, r5
  addo. r6, r5, r5
  mfxer r7
  blr
  #_ REGISTER_OUT r3 0x0000000080000000
  #_ REGISTER_OUT r6 0x0000000000000002
  #_ REGISTER_OUT r7 0x0000000080000000
  #_ REGISTER_OUT cr 0x50000000

test_addo_overflow_of_the_low_word_only:
  #_ REGISTER_IN r4 0x7FFFFFFFFFFFFFFF
  #_ REGISTER_IN r5 0x0000000000000001
  addo r3, r4, r5
  mfxer r7
  blr
  #_ REGISTER_OUT r3 0x8000000000000000
  #_ REGISTER_OUT r7 0x0000000000000000

test_nego_most_negative_word:
  #_ REGISTER_IN r4 0x0000000080000000
  nego r3, r4
  mfxer r7
  blr
  #_ REGISTER_OUT r3 0xFFFFFFFF80000000
  #_ REGISTER_OUT r7 0x00000000C0000000

test_subfo_rd_is_ra:
  #_ REGISTER_IN r4 0x0000000080000000
  #_ REGISTER_IN r5 0x0000000000000001
  subfo r4, r4, r5
  mfxer r7
  blr
  #_ REGISTER_OUT r4 0xFFFFFFFF80000001
  #_ REGISTER_OUT r7 0x00000000C0000000

test_mulldo_64_bit_overflow:
  #_ REGISTER_IN r4 0x0000000100000000
  #_ REGISTER_IN r5 0x0000000100000000
  mulldo r3, r4, r5
  mfxer r7
  blr
  #_ REGISTER_OUT r3 0x0000000000000000
  #_ REGISTER_OUT r7 0x00000000C0000000
