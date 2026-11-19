# Read-only vlenb overlap

The decoder parameter vlenbReadOverlap defaults to False. Enable it with:

~~~sh
--param=system.cpu[0].decoder[0].vlenbReadOverlap=True
~~~

Eligible accesses are CSRRS, CSRRC, CSRRSI and CSRRCI to vlenb with an encoded
source/uimm of zero. They use the existing IntAlu issue/FU/wakeup/writeback path
and a normally renamed integer destination. Other CSR forms retain their
original serialization. The option participates in the shared decode-cache
key, including when different decoders use different values.

CSR validity, privilege, host VS, virtual VS and precise fault checks still
execute. Reading vlenb does not write CSR state. Older serialized state writers
gate ordered dispatch; younger writers execute only at the ROB head. A
wrong-path result or fault is discarded by ordinary squash. No new speculative
state queue is needed. The eligibility test and Decode counters are O(1).

All vlenb write attempts trap, including writes whose value would be unchanged.
This legality correction also applies when overlap is disabled. Pure reads
with rd=0 still perform access checks.

Counters under system.cpu.decode:

| Counter | Meaning |
|---|---|
| vlenbReadsOverlapped | Decoded pure reads using normal integer execution |
| vlenbReadsSerialized | Decoded pure reads retaining CSR serialization |

Counts can include wrong-path decoding. Decode/Schedule debug and the lifetime
DB expose the actual instruction ordering. Integer execution timing is reused;
the option does not add a dedicated CSR queue or a fitted delay.

Validation and the reversible increment are preserved in:

~~~text
/nfs/home/hujun/workspace/OurCompArchGroup/experiments/vlenb-overlap-model-20261027/
~~~

The directed tests cover four pure-read forms, rd=0, same-value write attempts,
VS transitions, user/supervisor access, virtual VS, wrong paths, precise traps,
and a real instruction page fault carried through Fetch's generic NOP.
Default-off and enabled operator comparisons use the original frozen images.
Keep the same DDR model and parameters for performance comparisons.

The scalar-FP preparation and arithmetic completion/result-to-WB options are
independent model controls. Enabling vlenb overlap does not change their values,
IQ sizes, issue ports, register capacity, LR policy or old-vd eligibility.
