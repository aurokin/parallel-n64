# Runs the Count trace built without and with CPU_TIMING_INSTRUMENT and fails
# unless both succeed and print the same trace (emu.unit.cpu_timing_count_parity).
foreach(required TRACE_OFF TRACE_ON INSTRUMENT_OUT)
  if(NOT DEFINED ${required})
    message(FATAL_ERROR "${required} is not set")
  endif()
endforeach()

execute_process(COMMAND "${TRACE_OFF}"
  OUTPUT_VARIABLE trace_off RESULT_VARIABLE status_off)
execute_process(COMMAND "${TRACE_ON}" "${INSTRUMENT_OUT}"
  OUTPUT_VARIABLE trace_on RESULT_VARIABLE status_on)

if(NOT status_off EQUAL 0)
  message(FATAL_ERROR "trace without the instrument failed (${status_off}):\n${trace_off}")
endif()
if(NOT status_on EQUAL 0)
  message(FATAL_ERROR "trace with the instrument failed (${status_on}):\n${trace_on}")
endif()
string(LENGTH "${trace_off}" trace_length)
if(trace_length LESS 1000)
  message(FATAL_ERROR "trace is too short to prove anything (${trace_length} bytes)")
endif()
if(NOT trace_off STREQUAL trace_on)
  message(FATAL_ERROR "Count trace differs with CPU_TIMING_INSTRUMENT:\n"
    "--- without ---\n${trace_off}\n--- with ---\n${trace_on}")
endif()
message(STATUS "identical Count trace with and without the instrument (${trace_length} bytes)")
