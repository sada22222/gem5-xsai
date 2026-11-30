# Copyright (c) 2010, 2017 ARM Limited
# All rights reserved.
#
# The license below extends only to copyright in the software and shall
# not be construed as granting a license to any other intellectual
# property including but not limited to intellectual property relating
# to a hardware implementation of the functionality of the software
# licensed hereunder.  You may use the software subject to the license
# terms below provided that you ensure that this notice is replicated
# unmodified and in its entirety in all distributions of the software,
# modified or unmodified, in source code or in binary form.
#
# Copyright (c) 2006-2007 The Regents of The University of Michigan
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

"""Configure Matrix functional units, scheduling and coherent memory ingress."""

from m5.defines import buildEnv
from m5.util import fatal

if buildEnv['GEM5_ENABLE_MATRIX']:
    from m5.objects import IssuePort, IssueQue, SpecWakeupChannel
    from m5.objects.FuncUnit import FUDesc, OpDesc
    from common.FUScheduler import (
        IntRD, IntWR, KunminghuScheduler, KMHV3Scheduler,
    )

    MATRIX_INT_LATENCY = 1
    MATRIX_RELEASE_LATENCY = 1
    MATRIX_CSR_LATENCY = 1
    MATRIX_MMA_LATENCY = 1
    MATRIX_ARITH_LATENCY = 1
    MATRIX_SYNC_LATENCY = 1
    MATRIX_MEM_LATENCY = 3

    class MatrixIntFU(FUDesc):
        opList = [OpDesc(opClass='MatrixInt', opLat=MATRIX_INT_LATENCY)]

    class MatrixReleaseFU(FUDesc):
        opList = [OpDesc(opClass='MatrixRelease', opLat=MATRIX_RELEASE_LATENCY)]

    class MatrixCsrFU(FUDesc):
        opList = [OpDesc(opClass='MatrixCsr', opLat=MATRIX_CSR_LATENCY)]

    class MatrixMmaFU(FUDesc):
        opList = [OpDesc(opClass='MatrixMma', opLat=MATRIX_MMA_LATENCY)]

    class MatrixArithFU(FUDesc):
        opList = [OpDesc(opClass='MatrixArith', opLat=MATRIX_ARITH_LATENCY)]

    class MatrixSyncFU(FUDesc):
        opList = [
            OpDesc(opClass='MatrixSync', opLat=MATRIX_SYNC_LATENCY,
                   pipelined=False)
        ]

    class MatrixMemFU(FUDesc):
        opList = [OpDesc(opClass='MatrixMem', opLat=MATRIX_MEM_LATENCY)]


def RMiscRD(id, p):
    assert id < 16
    assert p < 4
    return (2 << 6) | (id << 2) | p


def RMiscWR(id, p):
    return (1 << 8) | RMiscRD(id, p)


def _add_matrix(scheduler, sync_iq, sync_port):
    # Release the existing vector before extending it so every child is
    # adopted together, including the new Matrix objects.
    iqs = list(scheduler.IQs)
    scheduler.clear_child('IQs')
    for iq in iqs:
        if iq.name == sync_iq:
            port = iq.oports[sync_port]
            units = list(port.fu)
            port.clear_child('fu')
            port.fu = units + [MatrixSyncFU()]
    int_mem = [iq.name for iq in iqs
               if str(iq.name).startswith(('intIQ', 'load', 'store', 'std'))]
    matrix_iqs = [
        IssueQue(name='matrixIntIQ', inports=2, size=16, oports=[
            IssuePort(fu=[MatrixIntFU()],
                      rp=[IntRD(12, 0), RMiscWR(0, 0)]),
            IssuePort(fu=[MatrixReleaseFU()],
                      rp=[IntRD(13, 1)])
        ], scheduleToExecDelay=2),
        IssueQue(name='matrixCsrIQ', inports=2, size=16, oports=[
            IssuePort(fu=[MatrixCsrFU()],
                      rp=[IntRD(12, 0), RMiscRD(0, 0),
                          IntWR(3, 0), RMiscWR(1, 0)])
        ], scheduleToExecDelay=2),
        IssueQue(name='matrixExecIQ', inports=2, size=16, oports=[
            IssuePort(fu=[MatrixMmaFU()],
                      rp=[RMiscRD(1, 0), RMiscRD(2, 0), RMiscRD(3, 0),
                          RMiscRD(4, 0), RMiscRD(5, 0), RMiscRD(6, 0)]),
            IssuePort(fu=[MatrixArithFU()],
                      rp=[RMiscRD(1, 1), RMiscRD(2, 1)])
        ], scheduleToExecDelay=2),
        IssueQue(name='matrixMemIQ', inports=2, size=16, oports=[
            IssuePort(fu=[MatrixMemFU()],
                      rp=[IntRD(14, 0), IntRD(15, 1),
                          RMiscRD(7, 0), RMiscRD(8, 0)])
        ], scheduleToExecDelay=3),
    ]

    matrix_bank = [iq.name for iq in matrix_iqs]
    scheduler.IQs = iqs + matrix_iqs
    channels = list(scheduler.specWakeupNetwork)
    scheduler.clear_child('specWakeupNetwork')
    scheduler.specWakeupNetwork = channels + [
        SpecWakeupChannel(srcs=int_mem, dsts=matrix_bank),
        SpecWakeupChannel(srcs=['matrixIntIQ'], dsts=matrix_bank),
        SpecWakeupChannel(srcs=['matrixCsrIQ'], dsts=[
            iq.name for iq in scheduler.IQs
            if str(iq.name).startswith('intIQ')] + matrix_bank),
    ]
    return scheduler


def MatrixKunminghuScheduler():
    if not buildEnv['GEM5_ENABLE_MATRIX']:
        fatal("Matrix scheduling requires a build with --enable-matrix")
    return _add_matrix(KunminghuScheduler(), 'intIQ3', 1)


if buildEnv['GEM5_ENABLE_MATRIX']:
    from common.xiangshan import XiangshanCore

    class MatrixXiangshanCore(XiangshanCore):
        enableMatrixBackend = True
        enableMatrixMemPort = True


def MatrixKMHV3Scheduler():
    if not buildEnv['GEM5_ENABLE_MATRIX']:
        fatal("Matrix scheduling requires a build with --enable-matrix")
    return _add_matrix(KMHV3Scheduler(), 'intIQ5', 0)


def MatrixXsaiVectorScheduler():
    if not buildEnv['GEM5_ENABLE_MATRIX']:
        fatal("Matrix scheduling requires a build with --enable-matrix")
    from common.FUScheduler import XsaiVectorScheduler
    return _add_matrix(XsaiVectorScheduler(), 'intIQ3', 1)


def MatrixKMHV3VectorScheduler(**kwargs):
    if not buildEnv['GEM5_ENABLE_MATRIX']:
        fatal("Matrix scheduling requires a build with --enable-matrix")
    from common.FUScheduler import KMHV3VectorScheduler
    return _add_matrix(KMHV3VectorScheduler(**kwargs), 'intIQ3', 1)


def configure_xsai_matrix_cpu(cpu, *, vector_banks=False):
    """Configure XSAI CPU resources with native V3 or XSAI vector queues."""
    if not buildEnv['GEM5_ENABLE_MATRIX']:
        fatal("XSAI Matrix preset requires a Matrix-enabled build")
    cpu.decodeWidth = 6
    cpu.renameWidth = 6
    cpu.commitWidth = 8
    cpu.numROBEntries = 160
    cpu.enableDispatchStage = True
    cpu.numDQEntries = [int(cpu.renameWidth)] if vector_banks else [32, 16, 16]
    cpu.dispWidth = [int(cpu.renameWidth)] if vector_banks else [8, 6, 6]
    cpu.numPhysIntRegs = 224
    cpu.numPhysFloatRegs = 192
    cpu.numPhysVecRegs = 128
    cpu.LQEntries = 72
    cpu.SQEntries = 56
    cpu.RARQEntries = 72
    cpu.RAWQEntries = 32
    cpu.SbufferEntries = 16
    cpu.SbufferEvictThreshold = 7
    if vector_banks:
        from common.FUScheduler import xsai_vector_banks
        cpu.scheduler = MatrixKMHV3VectorScheduler(vector_iqs=xsai_vector_banks)
    else:
        cpu.scheduler = MatrixKMHV3VectorScheduler()

    # The speculative FMUL wakeup assumes a three-cycle producer.
    cpu.scheduler.enableFpSpecWakeup = False
    cpu.floatCmpWritebackNextCycle = True
    for op in cpu.scheduler.descendants():
        if isinstance(op, OpDesc):
            if str(op.opClass) == 'FloatMult':
                op.opLat = 4
            elif str(op.opClass) == 'FloatCmp':
                # FALU bypasses one cycle after FU entry (opLat includes entry).
                op.opLat = 2

    # Match the declared XSAI Matrix IQ and RF topology on the KMHV2 base.
    # Each output retains its own FU: MSET/Release and MMA/Marith are pairs
    # of different functions, not duplicate launch ports for one function.
    matrix_iqs = {str(iq.name): iq for iq in cpu.scheduler.IQs
                  if str(iq.name).startswith('matrix')}
    matrix_iqs['matrixIntIQ'].size = 24
    matrix_iqs['matrixIntIQ'].oports[0].rp = [
        IntRD(0, 2), RMiscWR(0, 0)]
    matrix_iqs['matrixIntIQ'].oports[1].rp = [IntRD(2, 2)]
    # Only actual operands request ports. Retain the integer-source and
    # RMisc-destination slots for the existing general CSR write forms.
    matrix_iqs['matrixCsrIQ'].oports[0].rp = [
        IntRD(12, 0), RMiscRD(0, 0), IntWR(3, 1), RMiscWR(1, 0)]
    # MSET1 wins the shared MxRD0 over MMA in the declared RTL topology.
    # The current RTL OG0 Mx arbitration feedback needs separate validation.
    matrix_iqs['matrixExecIQ'].oports[0].rp = [
        RMiscRD(0, 1), RMiscRD(1, 0), RMiscRD(2, 0)]
    matrix_iqs['matrixExecIQ'].oports[1].rp = []
    matrix_iqs['matrixMemIQ'].oports[0].rp = [
        IntRD(8, 1), IntRD(9, 1), RMiscRD(3, 0), RMiscRD(4, 0)]

    # Local XSAI Parameters.scala has FEX but no VFEX speculative routes.
    # Preserve all Matrix and scalar routes; vector consumers use WB wakeup.
    for channel in cpu.scheduler.specWakeupNetwork:
        channel.srcs = [name for name in channel.srcs
                        if not str(name).startswith('vecIQ')]
        channel.dsts = [name for name in channel.dsts
                        if not str(name).startswith('vecIQ')]
    for decoder in cpu.decoder:
        # Stock V3 VecFMAC uses VectorFloatArith, not the XSAI MA subclass.
        decoder.vectorFloatMAClass = False
    topology = ("vecIQ=16/16/10 vectorPorts=2/2/1" if vector_banks else
                "vecIQ=16/16/16/16 vectorPorts=1/1/1/1")
    dispatch = "shared rename group" if vector_banks else "DQ=32/16/16"
    print("XSAI Matrix CPU preset: "
          f"vecPreg=128 {topology} "
          f"vectorWakeup=WB; dispatchStage=on {dispatch} "
          "matrixIQ=24/16/16/16 MatrixRF=XSAI-declared")


def configure_matrix_vector_fixed_timing(cpu):
    """Fold vector helper/split/merge staging into fixed per-uop delays.

    These values describe stage costs, not a fitted full-operator latency.
    They deliberately do not implement merge occupancy or port arbitration.
    Normal --param overrides are applied afterward by Simulation.
    """
    cpu.vectorAddressPrepareDelay = 3
    cpu.vectorLoadIssueDelay = 4
    cpu.vectorStoreIssueDelay = 4
    cpu.vectorScalarPrepareDelay = 3
    cpu.vectorMemCompletionDelay = 4
    cpu.vectorArithCompletionDelay = 1
    print("Matrix fixed vector timing enabled; final delays are recorded in config.json")


def matrix_l2_caches(options, system):
    return (list(system.l2_caches) if options.classic_l2 else
            [cache_slice.inner_cache for wrapper in system.l2_wrappers
             for cache_slice in wrapper.slices])


def configure_matrix_ingress(options, system):
    if not getattr(options, "matrix", False):
        return
    if (not options.caches or not options.l2cache or options.num_cpus != 1 or
            options.external_memory_system or options.memchecker):
        fatal("Matrix memory requires the validated single-core L1/shared-L2 "
              "coherent topology")
    if int(system.cache_line_size) != 64:
        fatal("Matrix memory plans require 64-byte cache lines")
    acquire = bool(options.matrix_rmw_acquire)
    retention = bool(options.matrix_rmw_retention)
    if retention and not acquire:
        fatal("Matrix RMW retention requires acquisition")
    for cpu, bus in zip(system.cpu, system.tol2bus_list):
        cpu.matrix_mem_port = bus.cpu_side_ports
        cpu.matrixRmwAcquire = acquire
    caches = matrix_l2_caches(options, system)
    for cache in caches:
        ways = int(cache.assoc)
        limit = options.matrix_rmw_max_ways_per_set
        if limit == -1:
            limit = min(ways - 1, ways // 2 + 1)
        if not 0 <= limit < ways:
            fatal("Matrix RMW quota must leave at least one ordinary way")
        cache.matrix_rmw_acquire = acquire
        cache.matrix_rmw_retention = retention
        cache.matrix_rmw_max_ways_per_set = limit
        print(f"Matrix L2 RMW {cache.path()}: acquire={int(acquire)} "
              f"retention={int(retention)} max_ways_per_set={limit}")
    for bus in system.tol2bus_list:
        bus.enable_matrix_response_lane = True
        bus.matrix_response_max_per_cycle = 2
        bus.enable_matrix_transactions = True
        bus.matrix_transaction_entries = 64
        bus.matrix_tracked_requests = 512
        bus.matrix_rmw_caches = caches if acquire else []
    if not options.classic_l2:
        for wrapper in system.l2_wrappers:
            for cache_slice in wrapper.slices:
                cache_slice.enable_matrix_resources = True


def config_matrix(options, system):
    if not buildEnv['GEM5_ENABLE_MATRIX']:
        fatal("Matrix configuration requires a build with --enable-matrix")
    if options.xiangshan_ecore:
        fatal("Matrix configuration requires the Kunminghu O3 preset")
    if (getattr(options, 'ruby', False) or not options.caches or
            not options.l2cache or options.num_cpus != 1 or
            options.external_memory_system or options.memchecker):
        fatal("Matrix memory requires the single-core L1/shared-L2 topology")
    if options.cacheline_size != 64:
        fatal("Matrix memory plans require 64-byte cache lines")
    for cpu in system.cpu:
        if not isinstance(cpu, MatrixXiangshanCore):
            fatal("Matrix configuration requires MatrixXiangshanCore")
        if int(cpu.numThreads) != 1:
            fatal("Matrix requires a single hardware thread")
        cpu.enableMatrixBackend = True
        cpu.enableMatrixMemPort = True
        cpu.scheduler = MatrixKunminghuScheduler()
