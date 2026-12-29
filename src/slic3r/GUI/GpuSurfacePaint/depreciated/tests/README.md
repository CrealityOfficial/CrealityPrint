# Retired GPU Journal test sources

These files preserve the Journal-specific regression cases and the original combined
fixtures before Page-only runtime admission. They are excluded from CMake.

Active tests retain CPU compatibility and Page receipt/history coverage. The active
GL fixture now seals Page receipts instead of reading or replaying Journal records.
The `*_journal_reference.cpp` copies are historical references, not alternate tests.
