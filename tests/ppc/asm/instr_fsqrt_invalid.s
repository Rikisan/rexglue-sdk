# The root of a negative value (or of minus infinity) is the default QNaN and
# raises VXSQRT, so the record forms set CR1 to FX and VX (0xA). The host's
# square root must run: knowing the operand's sign, the compiler could answer
# the NaN without it and raise nothing (fsqrts after 0881, clang; cases from
# xenia-edge's instr__gen_fsqrts.s, captured on the console).

# Operand not known to be in the single range (the range test, then the root).
test_fsqrts_invalid_minus_one_cr:
  #_ REGISTER_IN f1 0xBFF0000000000000
  fsqrts. f2, f1
  blr
  #_ REGISTER_OUT f1 0xBFF0000000000000
  #_ REGISTER_OUT f2 0x7FF8000000000000
  #_ REGISTER_OUT cr 0x0A000000

test_fsqrts_invalid_minus_2p31_cr:
  #_ REGISTER_IN f1 0xC1E0000000000000
  fsqrts. f2, f1
  blr
  #_ REGISTER_OUT f1 0xC1E0000000000000
  #_ REGISTER_OUT f2 0x7FF8000000000000
  #_ REGISTER_OUT cr 0x0A000000

test_fsqrts_invalid_minus_infinity_cr:
  #_ REGISTER_IN f1 0xFFF0000000000000
  fsqrts. f2, f1
  blr
  #_ REGISTER_OUT f1 0xFFF0000000000000
  #_ REGISTER_OUT f2 0x7FF8000000000000
  #_ REGISTER_OUT cr 0x0A000000

# Operand known to be in the single range (rounded by frsp): no range test.
test_fsqrts_invalid_known_single_cr:
  #_ REGISTER_IN f1 0xBFF0000000000000
  frsp f1, f1
  fsqrts. f2, f1
  blr
  #_ REGISTER_OUT f1 0xBFF0000000000000
  #_ REGISTER_OUT f2 0x7FF8000000000000
  #_ REGISTER_OUT cr 0x0A000000

# The double form.
test_fsqrt_invalid_minus_one_cr:
  #_ REGISTER_IN f1 0xBFF0000000000000
  fsqrt. f2, f1
  blr
  #_ REGISTER_OUT f1 0xBFF0000000000000
  #_ REGISTER_OUT f2 0x7FF8000000000000
  #_ REGISTER_OUT cr 0x0A000000

# A negative zero has a root: no exception.
test_fsqrts_minus_zero_cr:
  #_ REGISTER_IN f1 0x8000000000000000
  fsqrts. f2, f1
  blr
  #_ REGISTER_OUT f1 0x8000000000000000
  #_ REGISTER_OUT f2 0x8000000000000000
  #_ REGISTER_OUT cr 0x00000000
