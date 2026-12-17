# Changelog

## 1.4.1

- Active copies share one resampling clock and output ring, reducing the CPU each extra copy uses. Each copy keeps its switches, level, and meter.
- ARM builds use NEON for the same 32-tap filter and adaptive USB spare. The host replay matches 1.4.0 sample for sample.

## 1.4.0

- Tighter timing at small MPC buffers. The wait follows the buffer, and a buffer change settles straight away.
- Capture removed. Use the MPC sampler or Recorder.
- SDK 1.2 packaging.
- Track Edit and Sounds tile art.
