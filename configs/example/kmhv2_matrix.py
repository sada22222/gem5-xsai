"""Run KMHV2 Matrix with the XSAI timing preset and V3 vector IQs/FUs."""

import sys

from m5.objects import Root, XSDRRIPRP
from m5.util import addToPath, fatal

addToPath('../')
addToPath('../../')

from common import Simulation
from common.MatrixConfig import (
    MatrixKMHV3VectorScheduler,
    configure_matrix_vector_fixed_timing,
    configure_xsai_matrix_cpu,
    matrix_l2_caches,
)
from common.xiangshan import build_xiangshan_system, xiangshan_system_init
from util.solver.runtime.integration import maybe_handle_solver_runtime


def configure_xsai_timing(cpu):
    """Apply the execution and memory timing used for xsai-blas."""
    cpu.loadLinkedCacheAccess = True
    cpu.dataFenceSquashAfter = True
    cpu.scheduler.enableIntDivInputBuffer = True

    # Check a unit-stride load's old vd once, when the DQ hands it to the IQ.
    cpu.enableVectorConfigOverlap = True
    cpu.enableVectorOldVdElim = True
    cpu.vectorOldVdElimMode = 'load-dispatch-only'
    for decoder in cpu.decoder:
        decoder.vlenbReadOverlap = True
        decoder.vectorReductionTree = True
        decoder.vectorReductionOldVdControl = True
        decoder.vectorScalarHelpers = True
    for isa in cpu.isa:
        isa.vectorScalarHelpers = True

    # Vector execution units, operand reads and writeback ports.
    cpu.enableVectorSemanticTiming = True
    cpu.enableVectorFixedFuSharing = True
    cpu.vectorDivideUnits = 1
    cpu.vectorDivideInputEntries = 1
    cpu.enableVectorRfSharing = True
    cpu.enableVectorWbSharing = True
    cpu.vectorArithResultToWritebackDelay = 1
    cpu.vectorMemResultToWritebackDelay = 1

    # Vector memory admission, split and merge.
    cpu.enableVectorVlsuFrontend = True
    cpu.bankedStoreBufferEnqueue = True
    # Store data holds its SBuffer entry until the L1 hit/refill response.
    cpu.sbufferReleaseOnMiss = False
    cpu.vectorVlsuOperandStages = 2
    cpu.vectorVlsuIssueWidth = 2
    cpu.vectorVlsuLoadEntries = 8
    cpu.vectorVlsuStoreEntries = 8
    cpu.vectorVlsuOldestReserve = 1
    cpu.vectorVlsuLoadLowWatermark = 6
    cpu.vectorVlsuSplitLatency = 3
    cpu.vectorMergeBufferEntries = 16
    cpu.vectorMergeBufferOldestReserve = 1
    cpu.vectorMergeBufferDelay = 3
    cpu.vectorMergeBufferWidth = 2


if __name__ == '__m5_main__':
    args = xiangshan_system_init()
    args.matrix = True
    args.bp_type = 'DecoupledBPUWithBTB'
    args.l2_wrapper_hwp_type = 'L2CompositeWithWorkerPrefetcher'
    args.kmh_align = True
    assert not args.external_memory_system

    test_sys = build_xiangshan_system(args)
    if not args.ideal_cache:
        # Match the ordinary serialized L1-miss/L2-hit request-to-WB at 15
        # cycles. This shared return path retains L2 way-prediction savings.
        for bus in test_sys.tol2bus_list:
            bus.response_latency = 6
    # The standalone fixed-delay experiment historically uses legacy resources.
    preset = args.matrix_rtl_preset or (
        'legacy' if args.matrix_vector_fixed_timing else 'xsai')
    if preset == 'xsai-vector-banks' and args.matrix_vector_fixed_timing:
        fatal("xsai-vector-banks uses the semantic vector timing model")
    xsai = preset in ('xsai', 'xsai-vector-banks')
    for cpu in test_sys.cpu:
        if xsai:
            configure_xsai_matrix_cpu(cpu, vector_banks=preset == 'xsai-vector-banks')
        else:
            cpu.scheduler = MatrixKMHV3VectorScheduler()
            for decoder in cpu.decoder:
                decoder.vectorFloatMAClass = False

        if args.matrix_vector_fixed_timing:
            configure_matrix_vector_fixed_timing(cpu)
        elif xsai:
            configure_xsai_timing(cpu)
            if preset == 'xsai-vector-banks':
                cpu.enableVectorComplexDecode = True
                for decoder in cpu.decoder:
                    decoder.vectorKeepVlVf = True
                    decoder.vectorVidPrefix = True
                cpu.enableVectorVlSharing = True

    # Retention filters victim candidates; use one compatible policy for
    # all RMW modes so policy selection does not affect the comparison.
    for cache in matrix_l2_caches(args, test_sys):
        num_sets = int(cache.size) // (
            int(cache.assoc) * int(test_sys.cache_line_size))
        cache.replacement_policy = XSDRRIPRP(mode=2, num_sets=num_sets)

    root = Root(full_system=True, system=test_sys)
    if maybe_handle_solver_runtime(root, args):
        sys.exit(0)

    Simulation.run_vanilla(args, root, test_sys, None)
