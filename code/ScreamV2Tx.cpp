#include "RtpQueue.h"
#include "ScreamTx.h"
#ifdef _WIN32
#define NOMINMAX
#include <winSock2.h>
#else
#include <arpa/inet.h>
#endif


// === Some good to have features, SCReAM works also
//     with these disabled
// Fast start can resume if little or no congestion detected

// Rate update interval
static const uint32_t kRateAdjustInterval_ntp = 1311; // 20ms in NTP domain

// ==== Less important tuning parameters ====
// Min pacing interval and min pacing rate
static const float kMinPaceInterval = 10e-6f;
// Initial MSS, this is set quite low in order to make it possible to
//  use SCReAM with audio only
static const int kInitMss = 100;

// Min and max queue delay target
static const float kQueueDelayTargetMax = 0.3f; //s

// Queue delay trend and shared bottleneck detection
static const uint32_t kSlowUpdateInterval_ntp = 3277; // 50ms in NTP domain
// video rate estimation update period
static const uint32_t kRateUpdateInterval_ntp = 3277; // 100ms in NTP domain //3277; // 50ms in NTP domain
// Update period for MSS estimation
static const int kMssUpdateInterval_ntp = 65536;      // 1s in NTP

// Update interval for base delay history
static const uint32_t kBaseDelayUpdateInterval_ntp = 655360; // 10s in NTP doain

// Reset interval for base delay history when not L4S active
static const uint32_t kBaseDelayResetInterval_ntp = 3932160; // 60s in NTP doain
static const int kNumRateLimitRtts = 5;

// L4S alpha gain factor, for scalable congestion control
static const float kL4sG = 1.0f / 16;


// Min CWND in MSS
static const int kMinCwndMss = 3;

// Compensate for max 33/65536 = 0.05% clock drift
static const uint32_t kMaxClockdriftCompensation = 33;

// Time stamp scale
static const int kTimeStampAtoScale = 1024;

// Virtual SRTT, similar to Prague CC
static const float kSrttVirtual = 0.025f;

// Min congestion backoff interval 1966 = 30ms in NTP time
static const uint32_t kMinCongestionBackOffInterval_ntp = 1966u;

// Time constant for CE dentity averaging
static const float kCeDensityAlpha = 1.0f / 16;

// Min additive increase scaling
static const float kLowCwndScaleFactor = 1.0f;

// Time constant for queue delay average
static const float kQueueDelayAvgAlpha = 1.0f / 4;
static const float kQueueDelayMinLongAvgAlpha = 1.0f / 8;

// Packet overhead
static const int kPacketOverhead = 12 + 8; // RTP + UDP

// Excessive bytes in flight correction
static const float kBytesInFlightLimit = 0.9f;
static const float kMaxBytesInFlightLimitCompensation = 1.5f;

// Default recommended mss
static const int kRecommendedMss = 1200;
static const uint32_t kMssHoldTime = 10 * 65536;

// Post congestion delay [RTT]
static const int kPostCongestionDelayRtts = 200;

static const float kRelaxedPacingLimitLow = 0.8f;
static const float kRelaxedPacingLimitHigh = 1.0f;
static const float kMaxRelaxedPacingFactor = 5.0f;
static const float kRelaxedPacingFactorAlpha = 1.0f / 100; // 100 RTTs to reach kMaxRelaxedPacingFactor 

static const float kMinWindowHeadroom = 1.5f;

static const int kQueueDelayMinLongAvgUpdateRtts = 100;

static const float kLatencyDiffAlpha = 1.0f / 32;
static const float kLatencyDiffMargin1 = 0.001f;
static const float kLatencyDiffMargin2 = 0.010f;
static const float kLatencyDiffUpGain = 20.0f;
static const float kLatencyDiffDownGain = 2.0f;

static const float kLossRateThreshold = 0.01f;
static const float kPolicerLossRateThreshold = 0.1f;
static const float kBetaLossPolicer = 0.8f;
static const float kLossBetaSlow = 0.95f;

static const float kTotalAckedBitrateFraction = 0.8f;// Should be 0.8 when verified to be safe
static const int kCwndIUpdateHoldRtts = 50;
static const float kCwndIUpdateThreshold = 1.05f;

static const float kCyclicPacingGain = 1.2; 
static const int kPacingCycles = 4;

static const float kQueueDelayShortAvgAlpha = 1.0f / 5;
static const float kQueueDelayLongAvgAlpha = 1.0f / 50;

static const int kHighCwndRatio = 20;

static const int kNLargeQueueDelayLimit = 10;
static const float kQueueDelayTargetDecayFast = 0.9f;
static const float kQueueDelayTargetDecaySlow = 0.99f;


/*
* expFeature(s)
* 0x01 : Adaptive queueDelayTarget
*/

ScreamV2Tx::ScreamV2Tx(float lossBeta_,
    float ecnCeBeta_,
    float queueDelayTargetMin_,
    int cwnd_,
    float packetPacingHeadroom_,
    float maxAdaptivePacingRateScale_,
    float bytesInFlightHeadRoom_,
    float multiplicativeIncreaseScalefactor_,
    bool isL4s_,
    float maxWindowHeadroom_,
    bool enableSbd_,
    bool enableClockDriftCompensation_
) :
    ScreamTx(),
    lossBeta(lossBeta_),
    ecnCeBeta(ecnCeBeta_),
    queueDelayTargetMin(queueDelayTargetMin_),

    packetPacingHeadroom(packetPacingHeadroom_),
    maxAdaptivePacingRateScale(maxAdaptivePacingRateScale_),
    bytesInFlightHeadRoom(bytesInFlightHeadRoom_),
    multiplicativeIncreaseScalefactor(multiplicativeIncreaseScalefactor_),
    isL4s(isL4s_),
    maxWindowHeadroom(maxWindowHeadroom_),
    enableSbd(enableSbd_),
    enableClockDriftCompensation(enableClockDriftCompensation_),
    enableRatePolicerProtection(false),
    enableCyclicPacing(false),

    isEnablePacketPacing(true),
    isAutoTuneMinCwnd(false),
    enableRateUpdate(true),
    isUseExtraDetailedLog(false),
    isEnableRelaxedPacing(false),
    postCongestionDelayRtts(kPostCongestionDelayRtts),

    sRtt(0.05f), // Init SRTT to 50ms
    sRttSh(0.05f),
    sRtt_ntp(3277),
    sRttSh_ntp(3277),
    sRttShPrev_ntp(3277),
    currRtt(-1.0f),
    ackedOwd(0),
    baseOwd(UINT32_MAX),
    canResetBaseDelayHistory(false),

    queueDelay(0.0),
    queueDelayFractionAvg(0.0f),
    queueDelayTarget(queueDelayTargetMin),
    nRttsWithLargeQueueDelay(0),
    cwndRestoreValue(0),

    queueDelaySbdVar(0.0f),
    queueDelaySbdMean(0.0f),
    queueDelaySbdMeanSh(0.0f),
    queueDelaySbdSkew(0),

    queueDelayAvg(0.0f),
    queueDelayAvgPrev(0.0f),
    queueDelayMax(0.0f),
    queueDelayMin(1000.0),
    queueDelayMinLongAvg(0.0f),
    queueDelayShortAvg(0.0f),
    queueDelayLongAvg(0.0f),

    latencyDiffAvg(0.0f),
    latencyDiffCwndScale(1.0f),
    cwndILastUpdateT_ntp(0),

    bytesNewlyAcked(0),
    bytesNewlyAckedCe(0),
    bytesNewlyAckedLog(0),
    ecnCeMarkedBytesLog(0),

    mss(kInitMss),
    prevMss(kInitMss),
    nMssListItems(1),
    mssIndex(0),
    minPacketsInFlight(0),

    cwnd(kInitMss * 1),
    cwndMin(kInitMss * 2),

    cwndI(1),
    cwndRatio(0.001f),
    cwndIUpdateBlocked(false),
    cwndLow(1),
    maxPolicedCwnd(1.0e8f), // Really high value
    isMaxPolicedCwndUpdateBlocked(false),

    bytesInFlight(0),
    bytesInFlightLog(0),
    prevBytesInFlight(0),
    maxBytesInFlight(0),
    maxBytesInFlightPrev(0),
    isApplicationLimited(false),
    bytesInFlightRatio(0.0f),
    windowHeadroom(maxWindowHeadroom),

    bytesMarkedThisRtt(0),
    bytesDeliveredThisRtt(0),
    packetsMarkedThisRtt(0),
    packetsDeliveredThisRtt(0),

    lossEvent(false),
    wasLossEvent(false),
    lossEventRate(0.0f),
    ecnCeEvent(false),
    virtualCeEvent(false),
    isCeThisFeedback(false),
    fractionMarked(0.0f),
    lastFractionMarked(0.0f),
    l4sAlpha(0.1f),
    l4sAlphaLim(0.1f),
    ceDensity(1.0f),
    virtualL4sAlpha(0.0f),
    postCongestionScale(1.0f),
    reorderTime(kReorderTime),
    reorderTime_ntp(uint32_t(kReorderTime* sec2NtpScaleFactor + 0.5f)),
    lossRate(0.0f),
    isCongestionDetected(false),
    isEceDetected(false),

    rateTransmitted(0.0f),
    rateRtpAvg(0.0f),
    maxRate(0.0f),
    maxTotalBitrate(0.0f),
    rateTransmittedAvg(0.0f),

    isNewFrame(false),

    paceInterval_ntp(0),
    paceInterval(0.0f),
    adaptivePacingRateScale(1.0f),
    cyclicPacingIx(0),
    cyclicPacingGain(1.0),
    adjustedPacketPacingHeadroom(1.0f),
    relaxedPacingFactorScale(0.0f),

    baseOwdHistMin(UINT32_MAX),
    baseOwdHistPtr(0),
    queueDelayNormHistPtr(0),
    maxBytesInFlightHistIx(0),

    clockDriftCompensation(0),
    clockDriftCompensationInc(0),

    nStreams(0),

    fp_log(0),
    fp_txrxlog(0),
    completeLogItem(false),
    expFeature(0),


    isInitialized(false),
    initTime_ntp(0),
    lastCongestionDetectedT_ntp(0),
    lastRttT_ntp(0),
    lastMssUpdateT_ntp(0),
    lastSRttUpdateT_ntp(0),
    lastBaseOwdAddT_ntp(0),
    baseOwdResetT_ntp(0),
    lastSlowUpdateT_ntp(0),
    lastLossEventT_ntp(0),
    lastCeEventT_ntp(0),
    lastTransmitT_ntp(0),
    nextTransmitT_ntp(0),
    lastRateUpdateT_ntp(0),
    lastCwndUpdateT_ntp(0),
    lastQueueDelayAvgUpdateT_ntp(0),
    lastQueueDelayMinLongAvgUpdateT_ntp(0),
    lastL4sAlphaUpdateT_ntp(0),
    lastBaseDelayRefreshT_ntp(0),
    lastRateLimitT_ntp(0),
    lastMssChange_ntp(0),
    lastQueueDelayTargetUpdateT_ntp(0)

{
    strcpy(detailedLogExtraData, "");
    strcpy(timeString, "");

    if (cwnd_ == 0) {
        cwnd = kInitMss * 2;
    }
    else {
        cwnd = cwnd_;
    }

    for (int n = 0; n < kBaseOwdHistSize; n++)
        baseOwdHist[n] = UINT32_MAX;
    for (int n = 0; n < kQueueDelayNormHistSize; n++)
        queueDelayNormHist[n] = 0.0f;
    for (int n = 0; n < kMaxStreams; n++)
        streams[n] = NULL;
    for (int n = 0; n < kMaxBytesInFlightHistSize; n++)
        maxBytesInFlightHist[n] = 0;

    mssList[0] = kRecommendedMss;

    if (enableCyclicPacing) {
        adjustedPacketPacingHeadroom = std::max(1.0f, packetPacingHeadroom - (kCyclicPacingGain - 1.0f) / kPacingCycles);
    }
    else {
        adjustedPacketPacingHeadroom = packetPacingHeadroom;
    }
}


ScreamV2Tx::~ScreamV2Tx() {
    for (int n = 0; n < nStreams; n++)
        delete streams[n];
}


/*
* Register new stream
*/
void ScreamV2Tx::registerNewStream(RtpQueueIface* rtpQueue,
    uint32_t ssrc,
    float priority,
    float minBitrate,
    float startBitrate,
    float maxBitrate,
    float maxRtpQueueDelay,
    bool isAdaptiveTargetRateScale,
    float hysteresis,
    bool enableFrameSizeOverhead) {
    Stream* stream = new Stream(this,
        rtpQueue,
        ssrc,
        priority,
        minBitrate,
        startBitrate,
        maxBitrate,
        maxRtpQueueDelay,
        isAdaptiveTargetRateScale,
        hysteresis,
        enableFrameSizeOverhead);
    streams[nStreams++] = stream;
}

void ScreamV2Tx::updateBitrateStream(uint32_t ssrc,
    float minBitrate,
    float maxBitrate) {
    int id;
    Stream* stream = getStream(ssrc, id);
    stream->minBitrate = minBitrate;
    stream->maxBitrate = maxBitrate;
}

RtpQueueIface* ScreamV2Tx::getStreamQueue(uint32_t ssrc) {
    int id;
    Stream* stream = getStream(ssrc, id);
    if (stream == 0)
        return 0;
    else
        return stream->rtpQueue;
}

/*
* New media frame
*/
void ScreamV2Tx::newMediaFrame(uint32_t time_ntp, uint32_t ssrc, int bytesRtp, bool isMarker) {
    if (!isInitialized) initialize(time_ntp);

    if (isMarker) {
        isNewFrame = true;
    }

    int id;
    Stream* stream = getStream(ssrc, id);

    stream->newMediaFrame(time_ntp, bytesRtp, isMarker);
    stream->updateTargetBitrate(time_ntp);

    if (time_ntp - lastBaseDelayRefreshT_ntp < sRtt_ntp * 2 && time_ntp > sRtt_ntp * 2) {
        /*
        * _Very_ long periods of congestion can cause the base delay to increase
        * with the effect that the queue delay is estimated wrong, therefore we seek to
        * refresh the whole thing by deliberately allowing the network queue to drain
        * Clear the RTP queue for 2 RTTs, this will allow the queue to drain so that we
        * get a good estimate for the min queue delay.
        * This funtion is executed very seldom so it should not affect overall experience too much
        * This function is disabled when L4S is active as congestion queue build up is then
        * very limited
        */
        int cur_cleared = stream->rtpQueue->clear();
        if (cur_cleared) {
            std::cerr << logTag << " refresh " << time_ntp / 65536.0f << " RTP queue " << cur_cleared << " packets discarded for SSRC " << ssrc << std::endl;
            stream->cleared += cur_cleared;
        }
    }
    else {
        stream->bytesRtp += bytesRtp;
        stream->packetsRtp++;
        /*
        * Need to update MSS here, otherwise it will be nearly impossible to
        * transmit video packets, this because of the small initial MSS
        * which is necessary to make SCReAM work with audio only
        */
        int sizeOfNextRtp = stream->rtpQueue->sizeOfNextRtp();
        mss = std::max(mss, sizeOfNextRtp);
        cwnd = std::max(cwnd, cwndMin);
    }
}

/*
* Determine if OK to transmit RTP packet
*/
float ScreamV2Tx::isOkToTransmit(uint32_t time_ntp, uint32_t& ssrc) {
    if (!isInitialized) initialize(time_ntp);
    /*
    * Update rate estimated
    */
    uint32_t tmp = kRateUpdateInterval_ntp;

    if (time_ntp - lastRateUpdateT_ntp > tmp) {
        rateRtpAvg = 0.0f;
        rateTransmitted = 0.0f;
        for (int n = 0; n < nStreams; n++) {
            streams[n]->updateRate(time_ntp);
            rateTransmitted += streams[n]->rateTransmitted;
            rateRtpAvg += streams[n]->rateRtpAvg;
            if (n == 0)
                statistics->add(time_ntp, streams[0]->rateTransmitted, streams[0]->rateLost, streams[0]->rateCe, sRtt, queueDelay);
        }
        rateTransmittedAvg = 0.5f * rateTransmittedAvg + 0.5f * rateTransmitted;
        lastRateUpdateT_ntp = time_ntp;

        /*
        * Update maxRate
        */
        maxRate = 0.0f;
        for (int n = 0; n < nStreams; n++)
            maxRate += streams[n]->getMaxRate();

    }

    /*
    * Get index to the prioritized RTP queue
    */
    Stream* stream = getPrioritizedStream(time_ntp);

    if (stream == NULL)
        /*
        * No RTP packets to transmit
        */
        return -1.0f;
    ssrc = stream->ssrc;

    /*
    * Update bytes in flight history for congestion window validation
    */
    if (time_ntp - lastMssUpdateT_ntp > kMssUpdateInterval_ntp) {
        /*
        * In addition, reset MSS, this is useful in case for instance
        * a video stream is put on hold, leaving only audio packets to be
        * transmitted
        */
        prevMss = mss;
        mss = kInitMss;
        cwnd = std::max(cwnd, cwndMin);

        /*
        * Add a small clock drift compensation
        * for the case that the receiver clock is faster
        */
        clockDriftCompensation += clockDriftCompensationInc;

        lastMssUpdateT_ntp = time_ntp;
    }

    int sizeOfNextRtp = stream->rtpQueue->sizeOfNextRtp();
    if (sizeOfNextRtp == -1) {
        return -1.0f;
    }
    /*
    * Determine if window is large enough to transmit
    * an RTP packet. Allow at least 2*mss through to prevent that 
    * the ACK clocking stalls.
    */
    int sendWindow = std::max(cwnd, 2 * mss);
    bool exit = (bytesInFlight + sizeOfNextRtp) > sendWindow * windowHeadroom + getMss();
    
    /*
    * Enforce packet pacing
    */
    float retVal = 0.0f;
    uint32_t tmp_l = nextTransmitT_ntp - time_ntp;
    if (isEnablePacketPacing && (nextTransmitT_ntp > time_ntp) && (tmp_l < 0xFFFF0000)) {
        retVal = (nextTransmitT_ntp - time_ntp) * ntp2SecScaleFactor;
    }

    /*
    * A retransmission time out mechanism to avoid deadlock
    */
    if (time_ntp - lastTransmitT_ntp > 32768 && lastTransmitT_ntp < time_ntp) {
        for (int n = 0; n < kMaxTxPackets; n++) {
            stream->txPackets[n].isUsed = false;
        }
        bytesInFlight = 0;
        exit = false;
        retVal = 0.0f;
    }

    if (!exit) {
        /*
        * Return value 0.0 = RTP packet can be immediately transmitted
        */
        return retVal;
    }

    return -1.0f;
}

/*
* RTP packet transmitted
*/
float ScreamV2Tx::addTransmitted(uint32_t time_ntp,
    uint32_t ssrc,
    int size,
    uint16_t seqNr,
    bool isMark,
    float rtpQueueDelay,
    uint32_t timeStamp) {
    if (!isInitialized)
        initialize(time_ntp);

    int id;
    Stream* stream = getStream(ssrc, id);

    int ix = seqNr % kMaxTxPackets;
    Transmitted* txPacket = &(stream->txPackets[ix]);
    stream->hiSeqTx = seqNr;
    txPacket->timeTx_ntp = time_ntp;
    txPacket->rtpQueueDelay = rtpQueueDelay;
    txPacket->size = size;
    txPacket->seqNr = seqNr;
    txPacket->timeStamp = timeStamp;
    txPacket->isMark = isMark;
    txPacket->isUsed = true;
    txPacket->isAcked = false;
    txPacket->isAfterReceivedEdge = false;

    /*
    * Update bytesInFlight
    */
    bytesInFlight += size;
    bytesInFlightLog = std::max(bytesInFlightLog, bytesInFlight);

    stream->bytesTransmitted += size;
    lastTransmitT_ntp = time_ntp;
    stream->lastTransmitT_ntp = time_ntp;
    /*
    * Add credit to unserved streams
    */
    addCredit(time_ntp, stream, size);
    /*
    * Reduce used credit for served stream
    */
    subtractCredit(time_ntp, stream, size);

    /*
    * Update MSS and cwnd
    */
    mss = std::max(mss, size);
    cwnd = std::max(cwnd, cwndMin);

    /*
    * Determine when next RTP packet can be transmitted
    */
    if (isEnablePacketPacing)
        nextTransmitT_ntp = time_ntp + paceInterval_ntp;
    else
        nextTransmitT_ntp = time_ntp;
    return paceInterval;
}

static uint32_t    unused;
static uint32_t time_ntp_prev = 0;
void ScreamV2Tx::incomingStandardizedFeedback(uint32_t time_ntp,
    unsigned char* buf,
    int size) {

    if (!isInitialized) initialize(time_ntp);
    int ptr = 2;
    /*
    * read length in 32bit words
    */
    uint16_t length;
    memcpy(&length, buf + ptr, 2);
    length = ntohs(length);
    ptr += 2;
    /*
    * read RTCP sender SSRC
    */
    uint32_t ssrc_rtcp;
    memcpy(&ssrc_rtcp, buf + ptr, 4);
    ssrc_rtcp = ntohl(ssrc_rtcp);
    ptr += 4;
    /*
    * read report timestamp, it is located at the very end
    */
    uint32_t rts;
    memcpy(&rts, buf + length * 4, 4);
    rts = ntohl(rts);

    while (ptr != size - 4) {
        /*
        * read RTP source (stream) SSRC
        */
        uint32_t ssrc;
        memcpy(&ssrc, buf + ptr, 4);
        ssrc = ntohl(ssrc);
        ptr += 4;
        /*
        * read begin_seq and end_seq
        */
        uint16_t begin_seq, end_seq;
        uint16_t num_reports;
        memcpy(&begin_seq, buf + ptr, 2);
        ptr += 2;
        memcpy(&num_reports, buf + ptr, 2);
        ptr += 2;
        begin_seq = ntohs(begin_seq);
        num_reports = ntohs(num_reports);
        end_seq = begin_seq + num_reports - 1;

        /*
        * Validate RTCP feedback message
        * Discard out of order RTCP feedback,
        * they are quite rate but will mess up the entire
        * feedback handling if they are not taken care of.
        */
        int streamId = -1;
        Stream* stream = getStream(ssrc, streamId);
        if (stream == 0) {
            /*
            * Bogus RTCP?, the SSRC is wrong anyway, Skip
            */
            return;
        }

        uint16_t diff = end_seq - stream->hiSeqAck;
        bool isAckOoo = false;
        if (diff > 65000 && stream->hiSeqAck != 0 && stream->timeTxAck_ntp != 0) {
            /*
            * Out of order received ACKs are ignored but we allow some slack for OOO packets
            */
            uint16_t diff = stream->hiSeqAck - end_seq;
            isAckOoo = true;
            if (diff > 512) {
                return;
            }
        }
        uint32_t size_before = stream->rtpQueue->sizeOfQueue();
        uint16_t N = end_seq - begin_seq;
        
        if (num_reports > 16384 || ptr > size ||
            num_reports > (size - ptr) / 2) {
            return;
        }

        uint16_t nRx = 0;
        uint16_t first = 0;
        uint16_t last = 0;
        unused = 0;
        for (int n = 0; n < num_reports; n++) {
            uint16_t sn = begin_seq + n;
            uint16_t tmp_s;
            memcpy(&tmp_s, buf + ptr, 2);
            tmp_s = ntohs(tmp_s);
            ptr += 2;
            bool isRx = ((tmp_s & 0x8000) == 0x8000);
            if (isRx) {
                if (first == 0) {
                    first = n;
                }
                last = n;
                nRx++;
                /*
                * packet indicated as being received
                */
                uint8_t ceBits = (tmp_s & 0x6FFF) >> 13;
                uint32_t rxTime = (tmp_s & 0x1FFF) << 6; // Q10->Q16
                rxTime = rts - rxTime;
                incomingStandardizedFeedback(time_ntp, streamId, rxTime, sn, ceBits, n == N);
            }
        }
        if (isUseExtraDetailedLog) {
            time_ntp = time_ntp;
            float rtpQueueDelay = stream->rtpQueue->getDelay(time_ntp * ntp2SecScaleFactor);
            int Last = stream->rtpQueue->seqNrOfLastRtp();
            int pak_diff = (Last == -1) ? -1 : ((Last >= stream->hiSeqTx) ? (Last - stream->hiSeqTx) : Last + 0xffff - stream->hiSeqTx);
            printf("%s diff %d %6u %u beg_seq %u num_reps %u end_seq %u nRx %u unused %u sQ %d first %u last %u NrNext %d Last %d hiSeqTx %u hiSeqAck %u packetsRtp %lu rtpQueueDelay %f sRtt %f\n",
                logTag, pak_diff,
                time_ntp - time_ntp_prev, time_ntp, begin_seq, num_reports, end_seq, nRx, unused, size_before,
                first, last, stream->rtpQueue->seqNrOfNextRtp(), Last,
                stream->hiSeqTx, stream->hiSeqAck, stream->packetsRtp, rtpQueueDelay, sRtt);
            time_ntp_prev = time_ntp;
        }
        /*
        * Skip zeropadded two octets if odd number of octets reported for this SSRC
        */
        if ((N + 1) % 2 == 1) {
            ptr += 2;
        }
    }
}

/*
*  Mark ACKed RTP packets
*/
bool ScreamV2Tx::markAcked(uint32_t time_ntp,
    struct Transmitted* txPackets,
    uint16_t seqNr,
    uint32_t timestamp,
    Stream* stream,
    uint8_t ceBits,
    int& encCeMarkedBytesLog,
    bool isLast,
    bool& isMark) {

    bool isCe = false;
    int ix = seqNr % kMaxTxPackets;
    if (txPackets[ix].isUsed) {
        /*
        * RTP packet is in flight
        */
        Transmitted* tmp = &txPackets[ix];

        /*
        * Receiption of packet given by seqNr
        */
        if ((tmp->seqNr == seqNr) && !tmp->isAcked) {
            bytesDeliveredThisRtt += tmp->size;
            packetsDeliveredThisRtt += 1;
            isMark = tmp->isMark;
            statistics->addEcn(ceBits);
            if (ceBits == 0x03) {
                /*
                * Packet was CE marked, increase counter
                */
                bytesNewlyAckedCe += tmp->size;
                encCeMarkedBytesLog += tmp->size;
                bytesMarkedThisRtt += tmp->size;
                packetsMarkedThisRtt += 1;
                stream->bytesCe += tmp->size;
                stream->packetsCe++;
                isCe = true;
            }
            /*
            * Wrap-around safe update of timeStampAckHigh
            */
            uint32_t diff = tmp->timeStamp - stream->timeStampAckHigh;
            if (!stream->timeStampAckHighSet || diff < 50000) {
                stream->timeStampAckHigh = tmp->timeStamp;
                stream->timeStampAckHighSet = true;
            }

            stream->rtpQueueDelay = tmp->rtpQueueDelay;
            tmp->isAcked = true;
            ackedOwd = timestamp - tmp->timeTx_ntp;

            if (fp_txrxlog) {
                /*
                * Special trick with writing time stamps to avoid
                * single precision (float) issues
                */
                fprintf(fp_txrxlog, "%s, %d, %d.%04d, %d.%04d, %d.%04d\n", timeString, seqNr,
                    tmp->timeTx_ntp >> 16,
                    uint32_t((tmp->timeTx_ntp & 0xFFFF) * ntp2SecScaleFactor * 10000 + 0.5),
                    timestamp >> 16,
                    uint32_t((timestamp & 0xFFFF) * ntp2SecScaleFactor * 10000 + 0.5),
                    ackedOwd >> 16,
                    uint32_t((ackedOwd & 0xFFFF) * ntp2SecScaleFactor * 10000 + 0.5));
            }

            /*
            * Compute the queue delay i NTP domain (Q16)
            */
            estimateOwd(time_ntp);
            /*
            * Small compensation for positive clock drift
            */
            ackedOwd -= clockDriftCompensation;

            uint32_t qDel = ackedOwd - getBaseOwd();

            if (qDel > 0xFFFF0000 && clockDriftCompensation != 0) {
                /*
                * We have the case that the clock drift compensation is too large as it gives negative queue delays
                * reduce the clock drift compensation and restore qDel to 0
                */
                uint32_t diff = 0 - qDel;
                clockDriftCompensation -= diff;
                qDel = 0;
            }

            if (qDel > 0xFFFF0000 || clockDriftCompensation > 0xFFFF0000) {
                /*
                * TX and RX clock diff made qDel wrap around
                *  reset history
                */
                clockDriftCompensation = 0;
                clockDriftCompensationInc = 0;
                queueDelayMinLongAvg = 0.0f;
                queueDelay = 0.0f;
                for (int n = 0; n < kBaseOwdHistSize; n++)
                    baseOwdHist[n] = UINT32_MAX;
                baseOwd = UINT32_MAX;
                baseOwdHistMin = UINT32_MAX;
                baseOwdResetT_ntp = time_ntp;
                qDel = 0;
            }

            /*
            * Convert from NTP domain OWD to an OWD in [s]
            */
            queueDelay = qDel * ntp2SecScaleFactor;
            if (queueDelay < 0.001f) {
                /*
                * A long standing queue is avoided
                * no need to refresh the base delay for a foreseeable future
                */
                lastBaseDelayRefreshT_ntp = time_ntp - 3 * sRtt_ntp;
            }


            uint32_t rtt = time_ntp - tmp->timeTx_ntp;
            currRtt = rtt * ntp2SecScaleFactor;

            if (fp_log && (isUseExtraDetailedLog || isLast || isMark)) {
                fprintf(fp_log, "%s,%1.4f,%1.4f,", timeString, queueDelay, rtt * ntp2SecScaleFactor);
                completeLogItem = true;
            }

            if (rtt < 1000000 && isLast) {
                sRttShPrev_ntp = sRttSh_ntp;
                sRttSh_ntp = (7 * sRttSh_ntp + rtt) / 8;
                sRttSh = sRttSh_ntp * ntp2SecScaleFactor;
                if (time_ntp - lastSRttUpdateT_ntp > sRttSh_ntp) {
                    /*
                    * Update sRtt
                    */
                    if (isApplicationLimited && sRtt_ntp > sRttSh_ntp) {
                        /*
                        * Slow decay of sRtt if application limited and rtt is reduced.
                        * This avoids that the target bitrate is increased because of lower RTT when
                        * a media encoder produces output media at a lower bitrate than the target.
                        */
                        sRtt_ntp = (1023 * sRtt_ntp + sRttSh_ntp) / 1024;
                    }
                    else {
                        sRtt_ntp = (7 * sRtt_ntp + sRttSh_ntp) / 8;
                    }
                    sRtt = sRtt_ntp * ntp2SecScaleFactor;
                    lastSRttUpdateT_ntp = time_ntp;
                }
            }
            stream->timeTxAck_ntp = tmp->timeTx_ntp;
        }
    }
    else {
        unused++;
    }
    return isCe;
}


/*
* Detect lost RTP packets
*/
void ScreamV2Tx::detectLoss(uint32_t time_ntp, struct Transmitted* txPackets, uint16_t highestSeqNr, Stream* stream) {
    /*
    * Loop only through the packets that are covered by the last highest ACK - 512, this saves complexity
    * There is a faint possibility that we miss to detect large bursts of lost packets with this fix
    */
    int ix1 = highestSeqNr;
    ix1 = ix1 % kMaxTxPackets;
    int ix0 = stream->hiSeqAck;
    ix0 = ix0 % kMaxTxPackets;
    ix0 -= 512;
    int diff = std::min(uint16_t(32), uint16_t(highestSeqNr - stream->hiSeqAck));

    if (ix0 < 0) ix0 += kMaxTxPackets;
    int ixL0 = ix0 - diff;
    if (ixL0 < 0) {
        ixL0 += kMaxTxPackets;
        ix0 += kMaxTxPackets;
    }
    while (ix1 < ix0) {
        ix1 += kMaxTxPackets;
    }
    stream->hiSeqAck = highestSeqNr;

    /*
    * Mark unacked packets outside window as lost forever
    */
    for (int m = ixL0; m < ix0; m++) {
        int n = m % kMaxTxPackets;
        if (txPackets[n].isUsed) {
            Transmitted* tmp = &txPackets[n];
            if (!tmp->isAcked) {
                if (time_ntp - lastLossEventT_ntp > sRtt_ntp && lossBeta < 1.0f) {
                    setLossEvent();
                }
                if (fp_txrxlog) {
                    fprintf(fp_txrxlog, "%s, %d, %d.%04d, -1.0, -1.0\n", timeString, tmp->seqNr,
                        tmp->timeTx_ntp >> 16,
                        uint32_t((tmp->timeTx_ntp & 0xFFFF) * ntp2SecScaleFactor * 10000 + 0.5));
                }

                stream->bytesLost += tmp->size;
                stream->packetLost++;
                tmp->isUsed = false;
                stream->repairLoss = true;
                calculateLossRate(true);
            }
            tmp->isUsed = false;
        }
    }

    /*
    * Mark late packets as lost
    */
    for (int m = ix0; m <= ix1; m++) {
        int n = m % kMaxTxPackets;
        /*
        * Loop through TX packets
        */
        if (txPackets[n].isUsed) {
            Transmitted* tmp = &txPackets[n];
            /*
            * RTP packet is in flight
            */
            /*
            * Wrap-around safety net
            */
            uint32_t seqNrExt = tmp->seqNr;
            uint32_t highestSeqNrExt = highestSeqNr;
            if (seqNrExt < highestSeqNrExt && highestSeqNrExt - seqNrExt > 20000)
                seqNrExt += 65536;
            else if (seqNrExt > highestSeqNrExt && seqNrExt - highestSeqNrExt > 20000)
                highestSeqNrExt += 65536;

            /*
            * RTP packets with a sequence number lower
            * than or equal to the highest received sequence number
            * are treated as received even though they are not
            * This advances the send window, similar to what
            * SACK does in TCP
            */
            if (seqNrExt <= highestSeqNrExt && tmp->isAfterReceivedEdge == false) {
                bytesNewlyAcked += tmp->size;
                bytesNewlyAckedLog += tmp->size;
                bytesInFlight -= tmp->size;
                if (bytesInFlight < 0)
                    bytesInFlight = 0;
                stream->bytesAcked += tmp->size;
                tmp->isAfterReceivedEdge = true;
            }

            /*
            * Determine if RTP packet is ACKed beyond the allowed reording delay, or just lost
            * It is necessary to compensate for that the transmission events jump because of periodic video frames
            * the tsDiffCorrection makes a reference to transmission of earlier frames with same timestamp
            * to determine if a packet is lost.
            */
            uint32_t tsDiffCorrection = (uint32_t)(65536.0f * (stream->timeStampAckHigh - tmp->timeStamp) / stream->timeStampClockRate);
            if (tmp->timeTx_ntp + reorderTime_ntp + tsDiffCorrection < stream->timeTxAck_ntp && !tmp->isAcked) {
                /*
                * Packet ACK is delayed more than reorderTime_ntp after an ACK of a higher SN packet,
                * compensated for timestamp jumps for new frames.
                * Raise a loss event and remove from TX list
                */
                if (time_ntp - lastLossEventT_ntp > sRtt_ntp && lossBeta < 1.0f) {
                    setLossEvent();
                }
                stream->bytesLost += tmp->size;
                stream->packetLost++;
                tmp->isUsed = false;
                stream->repairLoss = true;
                calculateLossRate(true);
            }
            else if (tmp->isAcked) {
                tmp->isUsed = false;
                calculateLossRate(false);
            }
        }
    }
}

float ScreamV2Tx::getTargetBitrate(uint32_t time_ntp, uint32_t ssrc) {
    int id;
    float rate = getStream(ssrc, id)->getTargetBitrate();
    /*
    * Check if queue delay is constantly high either because of clock drift
    * or a standing queue. If that is the case, base delay history is reset.
    */
    if (queueDelayMinLongAvg > queueDelayTarget / 8) {
        /*
        * The base delay may slowly creep up when SCReAM operates only on
        * detection of estimated one way delay. The reason can be clock drift
        * or standing queue. A short period with reduced target bitrate and
        * simultaneous reset on the base delay history fixes this problem
        */
        if (time_ntp - lastRateLimitT_ntp > kBaseDelayResetInterval_ntp) {
            lastRateLimitT_ntp = time_ntp;
        }
        uint32_t tmp = time_ntp - lastRateLimitT_ntp;
        uint32_t tmp2 = std::max(6554u, kNumRateLimitRtts * sRtt_ntp); // At least 100ms reduced rate
        if (tmp < tmp2) {
            rate *= 0.5f;
            canResetBaseDelayHistory = true;
        }
        else {
            if (canResetBaseDelayHistory) {
                /*
                * Reset base delay history
                */
                clockDriftCompensation = 0;
                clockDriftCompensationInc = 0;
                queueDelayMinLongAvg = 0.0f;
                queueDelay = 0.0f;
                for (int n = 0; n < kBaseOwdHistSize; n++)
                    baseOwdHist[n] = UINT32_MAX;
                baseOwd = UINT32_MAX;
                baseOwdHistMin = UINT32_MAX;
                baseOwdResetT_ntp = time_ntp;
                canResetBaseDelayHistory = false;
            }
        }
    }
    return  rate;
}

void ScreamV2Tx::setTargetPriority(uint32_t ssrc, float priority) {
    int id;
    Stream* stream = getStream(ssrc, id);
    stream->targetPriority = priority;
    stream->targetPriorityInv = 1.0f / priority;
}

void ScreamV2Tx::getLogHeader(char* s) {
    sprintf(s,
        "LogName,queueDelay,queueDelayMax,queueDelayMinSlowAvg,sRtt,cwnd,bytesInFlightLog,rateTransmitted,isInFastStart,curMss,rtpQueueDelay,rtpQueueBytes,rtpQueueSize,targetBitrate,rateRtp,packetsRtp,rateTransmittedStream,rateAcked,rateLost,rateCe,packetsCe,hiSeqTx,hiSeqAck,SeqDiff,packetetsRtpCleared,packetsLost");
}

void ScreamV2Tx::getLog(float time, char* s, uint32_t ssrc, bool clear) {
    int inFlightMax = bytesInFlight;
    sprintf(s, "%s Log, %4.3f, %4.3f, %4.3f, %4.3f, %6d, %6d, %6.0f, %1d, %d,",
        logTag, queueDelay, queueDelayMax, queueDelayMinLongAvg, sRtt,
        cwnd, bytesInFlightLog, rateTransmittedAvg / 1000.0f, 0, mssList[mssIndex]);
    bytesInFlightLog = bytesInFlight;
    queueDelayMax = 0.0;
    for (int n = 0; n < nStreams; n++) {
        Stream* tmp = streams[n];
        if (ssrc != 0 && tmp->ssrc != ssrc) {
            continue;
        }
        char s2[200];
        sprintf(s2, "%4.3f, %d,%d,%6.0f, %6.0f, %lu, %6.0f, %6.0f, %5.0f, %5.0f, %lu, %5d, %5d, %d, %lu,%lu",
            //std::max(0.0f, tmp->rtpQueue->getDelay(time)),
            std::max(0.0f, tmp->rtpQueueDelay),
            tmp->rtpQueue->bytesInQueue(),
            tmp->rtpQueue->sizeOfQueue(),
            tmp->targetBitrate / 1000.0f, tmp->rateRtpAvg / 1000.0f,
            tmp->packetsRtp,
            tmp->rateTransmittedAvg / 1000.0f, tmp->rateAcked / 1000.0f,
            tmp->rateLost / 1000.0f, tmp->rateCe / 1000.0f,
            tmp->packetsCe,
            tmp->hiSeqTx,
            tmp->hiSeqAck,
            tmp->hiSeqTx - tmp->hiSeqAck,
            tmp->cleared, tmp->packetLost);
        strcat(s, s2);
        if (clear) {
            tmp->packetsRtp = 0;
            tmp->packetsCe = 0;
            tmp->cleared = 0;
            tmp->packetLost = 0;
        }
    }
}

void ScreamV2Tx::getShortLog(float time, char* s) {
    int inFlightMax = bytesInFlight;
    sprintf(s, "%s %4.3f, %4.3f, %6d, %6d, %6.0f, %1d, ",
        logTag, queueDelay, sRtt,
        cwnd, bytesInFlightLog, rateTransmittedAvg / 1000.0f, 0);
    bytesInFlightLog = bytesInFlight;
    queueDelayMax = 0.0;
    for (int n = 0; n < nStreams; n++) {
        Stream* tmp = streams[n];
        char s2[200];
        sprintf(s2, "%4.3f, %6.0f, %6.0f, %6.0f, %5.0f, %5.0f,",
            std::max(0.0f, tmp->rtpQueueDelay),// tmp->rtpQueue->getDelay(time)),
            tmp->targetBitrate / 1000.0f, tmp->rateRtpAvg / 1000.0f,
            tmp->rateTransmittedAvg / 1000.0f,
            tmp->rateLost / 1000.0f, tmp->rateCe / 1000.0f);
        strcat(s, s2);
    }
}

void ScreamV2Tx::getVeryShortLog(float time, char* s) {
    int inFlightMax = bytesInFlight;
    sprintf(s, "%s %4.3f, %4.3f, %6d, %6d, %6.0f, ",
        logTag, queueDelay, sRtt,
        cwnd, bytesInFlightLog, rateTransmittedAvg / 1000.0f);
    bytesInFlightLog = bytesInFlight;
    queueDelayMax = 0.0;
    for (int n = 0; n < 1; n++) {
        Stream* tmp = streams[n];
        char s2[200];
        sprintf(s2, "%5.0f, %5.0f, ",
            tmp->rateLost / 1000.0f, tmp->rateCe / 1000.0f);
        strcat(s, s2);
    }
}

float ScreamV2Tx::getQualityIndex(float time, float thresholdRate, float rttMin) {
    /*
    * The quality index is an approximate value of the streaming quality and takes the bitrate
    * the RTT and the RTP queue delay into account.
    * The quality index is a value between 0 and 100% and gives an impression of the
    * experienced quality e.g in remote control applications.
    * Note that this is not a MOS score!.
    */
    float qualityIndex = std::max(0.0f, std::min(1.0f, (rateTransmittedAvg - thresholdRate * 0.1f) / (thresholdRate * 0.9f)));
    qualityIndex *= std::max(0.0f, (0.1f - streams[0]->rtpQueue->getDelay(time)) / 0.1f);
    qualityIndex *= std::max(0.0f, std::min(1.0f, (4 * rttMin - (sRtt - rttMin)) / (4 * rttMin)));
    return qualityIndex * 100.0f;
}

bool ScreamV2Tx::isLossEpoch(uint32_t ssrc) {
    int id;
    return  getStream(ssrc, id)->isLossEpoch();
}

void ScreamV2Tx::initialize(uint32_t time_ntp) {
    isInitialized = true;
    lastSRttUpdateT_ntp = time_ntp;
    lastBaseOwdAddT_ntp = time_ntp;
    baseOwdResetT_ntp = time_ntp;
    lastSlowUpdateT_ntp = time_ntp;
    lastLossEventT_ntp = time_ntp;
    lastCeEventT_ntp = 0;
    lastTransmitT_ntp = time_ntp;
    nextTransmitT_ntp = time_ntp;
    lastRateUpdateT_ntp = time_ntp;
    lastRttT_ntp = time_ntp;
    lastBaseDelayRefreshT_ntp = time_ntp - 1;
    lastL4sAlphaUpdateT_ntp = time_ntp;
    lastMssUpdateT_ntp = time_ntp;
    initTime_ntp = time_ntp;
    lastCongestionDetectedT_ntp = 0;
    lastQueueDelayAvgUpdateT_ntp = time_ntp;
    lastQueueDelayMinLongAvgUpdateT_ntp = time_ntp;
    lastRateLimitT_ntp = time_ntp;
    lastMssChange_ntp = time_ntp;
    cwndILastUpdateT_ntp = time_ntp;
    lastQueueDelayTargetUpdateT_ntp = time_ntp;
}

float ScreamV2Tx::getTotalTargetBitrate() {
    float totalTargetBitrate = 0.0f;
    for (int n = 0; n < nStreams; n++) {
        totalTargetBitrate += streams[n]->targetBitrate;
    }
    return totalTargetBitrate;
}

float ScreamV2Tx::getTotalMaxBitrate() {
    float totalMaxBitrate = 0.0f;
    for (int n = 0; n < nStreams; n++) {
        totalMaxBitrate += streams[n]->maxBitrate;
    }
    return totalMaxBitrate;
}

/*
* Get total acked bitrate for all streams
*/
float ScreamV2Tx::getTotalRateAcked() {
    float totalRateAcked = 0.0f;
    for (int n = 0; n < nStreams; n++) {
        totalRateAcked += streams[n]->rateAcked;
    }
    return totalRateAcked;
}

/*
* Get total acked bitrate for all streams
*/
float ScreamV2Tx::getTotalRateAckedMax() {
    float totalRateAckedMax = 0.0f;
    for (int n = 0; n < nStreams; n++) {
        totalRateAckedMax += streams[n]->rateAckedMax;
    }
    return totalRateAckedMax;
}
/*
* Get total transmitted bitrate for all streams
*/
float ScreamV2Tx::getTotalTransmittedBitrate() {
    float totalTransmittedBitrate = 0.0f;
    for (int n = 0; n < nStreams; n++) {
        totalTransmittedBitrate += streams[n]->rateTransmitted;
    }
    return totalTransmittedBitrate;
}

/*
* New incoming feedback
*/
void ScreamV2Tx::incomingStandardizedFeedback(uint32_t time_ntp,
    int streamId,
    uint32_t timestamp,
    uint16_t seqNr,
    uint8_t ceBits,
    bool isLast) {

    Stream* stream = streams[streamId];
    Transmitted* txPackets = stream->txPackets;
    completeLogItem = false;
    prevBytesInFlight = bytesInFlight;
    maxBytesInFlight = std::max(bytesInFlight, maxBytesInFlight);


    /*
    * Mark received packets, given by the ACK vector
    */
    bool isMark = false;
    isCeThisFeedback |= markAcked(time_ntp, txPackets, seqNr, timestamp, stream, ceBits, ecnCeMarkedBytesLog, isLast, isMark);
    /*
    * Detect lost packets
    */
    if (isUseExtraDetailedLog || isLast || isMark) {
        detectLoss(time_ntp, txPackets, seqNr, stream);
    }

    if (isLast) {
        if (time_ntp - lastLossEventT_ntp > sRtt_ntp) { 
            if (isCeThisFeedback) {
                isEceDetected = true;
                relaxedPacingFactorScale = 0.0;
                ecnCeEvent = true;
                lastLossEventT_ntp = time_ntp;
                lastCeEventT_ntp = time_ntp;
            }
        }

        if (!isEnablePacketPacing) {
            /*
            * The CE density is a metric of the fraction of updated RTCP
            * feedback that indicates CE marking when congestion occurs
            * This scales down the CE mark fraction when packet pacing
            * is disabled
            *
            */
            if (isCeThisFeedback)
                ceDensity += kCeDensityAlpha;
            ceDensity *= 1.0f - kCeDensityAlpha;
            ceDensity = std::max(0.25f, ceDensity);
        }

        isCeThisFeedback = false;
        if (isL4s) {
            /*
            * L4S mode compute a congestion scaling factor that is dependent on the fraction
            * of ECN marked packets
            */
            if (time_ntp - lastL4sAlphaUpdateT_ntp > std::min(655u, sRtt_ntp)) { // Update at least every 10ms
                lastL4sAlphaUpdateT_ntp = time_ntp;
                fractionMarked = 0.0f;
                if (bytesDeliveredThisRtt > 0) {
                    fractionMarked = float(packetsMarkedThisRtt) / float(packetsDeliveredThisRtt);

                    if (fractionMarked == 1.0f) {
                        /*
                        * Likely a fast reduction in throughput, reset ceDensity
                        * so that CWND is reduced properly
                        */
                        ceDensity = 1.0;
                    }

                    /*
                    * Scale down fractionMarked if packet pacing is disabled
                    */
                    fractionMarked *= ceDensity;

                    /*
                    * L4S alpha (backoff factor) is averaged and limited
                    */
                    l4sAlpha = std::min(1.0f, kL4sG * fractionMarked + (1.0f - kL4sG) * l4sAlpha);

                    bytesDeliveredThisRtt = 0;
                    bytesMarkedThisRtt = 0;
                    packetsDeliveredThisRtt = 0;
                    packetsMarkedThisRtt = 0;
                    lastFractionMarked = fractionMarked;
                }
            }
        }
        else {
            l4sAlpha = 0.0f;
        }

        if (time_ntp - lastQueueDelayAvgUpdateT_ntp > std::min(kMinCongestionBackOffInterval_ntp, sRtt_ntp)) {
            /*
            * Relaxed pacing is restricted when packets are CE marked, this avoids that a high pacing rate hits shallow L4S queues 
            * when link capacity is higher than the max target bitrate
            */
            relaxedPacingFactorScale += kRelaxedPacingFactorAlpha;
            relaxedPacingFactorScale = std::min(1.0f, relaxedPacingFactorScale);

            /*
            * Implement cyclic pacing, this periodically increases the pacing rate to test the bottleneck capacity
            */
            cyclicPacingIx++;
            if (cyclicPacingIx == kPacingCycles) {
                cyclicPacingIx = 0;
                if (enableCyclicPacing) {
                    cyclicPacingGain = kCyclicPacingGain;
                }
            }
            else {
                cyclicPacingGain = 1.0;
            }


            /*
            * Update a long term average of the min queue delay. This is used to take clock drift into account
            * and also to be able to reset the queue delay history if clock drift becomes too large
            */
            if (time_ntp - lastQueueDelayMinLongAvgUpdateT_ntp > sRtt_ntp * kQueueDelayMinLongAvgUpdateRtts) {
                if (queueDelayMin < queueDelayMinLongAvg) {
                    queueDelayMinLongAvg = queueDelayMin;
                }
                else {
                    queueDelayMinLongAvg = kQueueDelayMinLongAvgAlpha * queueDelayMin + (1.0f - kQueueDelayMinLongAvgAlpha) * queueDelayMinLongAvg;
                }
                queueDelayMin = 1000.0;
                lastQueueDelayMinLongAvgUpdateT_ntp = time_ntp;
            }

            /*
            * Compute a more slowly varying queue delay estimate
            */
            float tmp = queueDelay - queueDelayMinLongAvg;
            if (tmp < queueDelayAvg) {
                queueDelayAvg = tmp;
            }
            else {
                queueDelayAvg = (1.0f - kQueueDelayAvgAlpha) * queueDelayAvg + kQueueDelayAvgAlpha * tmp;
            }
            calculateQueueDelayTarget(time_ntp);

            queueDelayShortAvg = (queueDelay - queueDelayMinLongAvg) * kQueueDelayShortAvgAlpha + queueDelayShortAvg * (1.0f - kQueueDelayShortAvgAlpha);
            queueDelayLongAvg = (queueDelay - queueDelayMinLongAvg) * kQueueDelayLongAvgAlpha + queueDelayLongAvg * (1.0f - kQueueDelayLongAvgAlpha);

            if (!isCongestionDetected) {
                queueDelayLongAvg = queueDelayShortAvg;
            }

            float latencyDiff = std::max(0.0f, queueDelayShortAvg - queueDelayLongAvg);

            if (isCongestionDetected) {
                float tmp = std::min(kLatencyDiffMargin1, latencyDiff - kLatencyDiffMargin1);
                if (tmp > 0.0f) {
                    /*
                    * Reduce increase if queueDelay is small. This avoids that latencyDiffAvg increases
                    * if queue delay is very small but still varying
                    */
                    float tmp2 = std::min(1.0f, queueDelayAvg / kLatencyDiffMargin2);
                    latencyDiffAvg += kLatencyDiffUpGain * tmp * tmp2;
                } else {
                    latencyDiffAvg += kLatencyDiffDownGain * tmp;
                }
                latencyDiffAvg = std::max(0.0f, std::min(1.0f, latencyDiffAvg));
            }
            latencyDiffCwndScale = std::max(0.0f, 1.0f - latencyDiffAvg);


            /*
            * Increase maxPolicedCwnd with a time constant of 1000RTTs
            */
            maxPolicedCwnd = std::min(1.0e8f, maxPolicedCwnd * 1.001f);

            /*
            * This code fakes ECN-CE events when either ECN or L4S is not enabled or in case packets are not
            * marked in the network
            * The l4sAlphaLim condition is to avoid to use this when we are reasonable sure
            * that packets are L4S marked. The reason is that the queue delay can sometimes suffer from issues with
            * clock drift
            * Use the average queue delay to avoid over reaction to lower later retransmissions
            */

            if (queueDelayAvg > queueDelayTarget / 2.0f &&
                time_ntp - lastLossEventT_ntp > sRtt_ntp) {
                virtualCeEvent = true;
                /*
                 * A virtual L4S alpha is calculated based on the estimated queue delay
                 * Virtual L4S marking sets in with increased back-off as soon as the queue delay
                 * exceeds queueDelayTarget/2. With a queueDelayTarget=60ms this gives a 30ms margin
                 * against clock drift and clock skipping errors
                 * Allow up to 4 times higher virtual marking rate than the reference l4sAlphaLim
                 */
                virtualL4sAlpha = std::min(1.0f, std::max(0.0f, (queueDelayAvg - queueDelayTarget / 2.0f) / (queueDelayTarget / 2.0f)));

                /*
                * Scale down virtualL4sAlpha if the queue delay appears to decrease
                */
                if (queueDelayAvg < queueDelayAvgPrev) {
                    /*
                    * Queue delay decreases, set virtualL4sAlpha to zero
                    */
                    virtualL4sAlpha = 0.0f;
                }
            }


            lastQueueDelayAvgUpdateT_ntp = time_ntp;
        }


        if (sRttShPrev_ntp > sRttSh_ntp && fractionMarked == 1.0f) {
            /*
            * L4S marking may have too high marking thresholds, the result is that queues
            * can become large that CE marking stays too long. This inhibits CE marking if the RTT reduces, which
            * is a reasonably safe sign that queues begin to deplete
            */
            ecnCeEvent = false;
        }

        if (lossEvent || ecnCeEvent || virtualCeEvent) {
            lastLossEventT_ntp = time_ntp;
            isCongestionDetected = true;
            cyclicPacingGain = 1.0;
        }

        if (lastCwndUpdateT_ntp == 0)
            lastCwndUpdateT_ntp = time_ntp;

        if (time_ntp - lastCwndUpdateT_ntp > std::min(kMinCongestionBackOffInterval_ntp, sRtt_ntp) ||
            lossEvent || ecnCeEvent || virtualCeEvent || isNewFrame) {
            /*
            * There is no gain with a too frequent CWND update
            * An update every 10ms is fast enough even at very high high bitrates
            * Expections are loss or CE events
            * or when a new frame arrives, in which case the packet pacing rate needs an update
            */
            bytesInFlightRatio = std::min(1.0f, float(prevBytesInFlight) / cwnd);

            updateCwnd(time_ntp);
            for (int n = 0; n < nStreams; n++) {
                Stream* tmp = streams[n];
                tmp->updateTargetBitrate(time_ntp);
            }
            ecnCeEvent = false;
            virtualCeEvent = false;
            lastCwndUpdateT_ntp = time_ntp;
            isNewFrame = false;
        }

    }

    float time = time_ntp * ntp2SecScaleFactor;

    if (isUseExtraDetailedLog || isLast || isMark) {
        if (fp_log && completeLogItem) {
            fprintf(fp_log, " %d,%d,%d,%1.0f,%d,%d,%d,%d,%1.0f,%1.0f,%1.0f,%1.0f,%1.0f,%d,%1.0f,%3.3f, %d, %3.2f, %3.3f",
                cwnd, bytesInFlight, 0, rateTransmittedAvg, streamId, seqNr, bytesNewlyAckedLog, ecnCeMarkedBytesLog,
                stream->rateRtpAvg, stream->rateTransmittedAvg, stream->rateAcked, stream->rateLost, stream->rateCe,
                isMark, stream->targetBitrate, stream->rtpQueueDelay, cwndI, latencyDiffCwndScale, queueDelayTarget);
            if (strlen(detailedLogExtraData) > 0) {
                fprintf(fp_log, ",%s", detailedLogExtraData);
            }
            bytesNewlyAckedLog = 0;
            ecnCeMarkedBytesLog = 0;
        }
        if (fp_log && completeLogItem) {
            fprintf(fp_log, "\n");
        }
    }
}



void ScreamV2Tx::updateCwndI(uint32_t time_ntp) {
    if (cwnd > cwndLow * kCwndIUpdateThreshold ||
        time_ntp - cwndILastUpdateT_ntp > kCwndIUpdateHoldRtts * sRtt_ntp) {
        cwndIUpdateBlocked = false;
    }
    if (!cwndIUpdateBlocked) {
        cwndI = cwnd;
        cwndIUpdateBlocked = true;
        cwndILastUpdateT_ntp = time_ntp;
        cwndLow = cwnd;
    }
}

/*
* Update the  congestion window
*/
void ScreamV2Tx::updateCwnd(uint32_t time_ntp) {
    if (lastCwndUpdateT_ntp == 0)
        lastCwndUpdateT_ntp = time_ntp;

    float lossDistanceScale = std::max(0.0f, std::min(1.0f,
        ((time_ntp - lastLossEventT_ntp) / 65536.0f / sRtt - 4.0f) / 4.0f));

    queueDelayMin = std::min(queueDelayMin, queueDelay);
    queueDelayMax = std::max(queueDelayMax, queueDelay);

    float time = time_ntp * ntp2SecScaleFactor;

    /*
    * An averaged version of the queue delay fraction
    * neceassary in order to make video rate control robust
    * against jitter
    */
    queueDelayFractionAvg = 0.9f * queueDelayFractionAvg + 0.1f * getQueueDelayFraction();

    /*
    * Compute paceInterval
    */
    paceInterval = kMinPaceInterval;
    adaptivePacingRateScale = 1.0;
    if (isEnablePacketPacing) {
        /*
        * Compute adaptivePacingRateScale across all streams, the goal is to compute
        * a best guess of the appropriate adaptivePacingRateScale given the individual streams
        * adaptivePacingRateScale and their respective rates.
        * The scaling with the individual rates for the streams is based on the rationale that
        * a low bitrate stream does not contribute much to the total packet pacing rate.
        */
        float tmp1 = 0.0f;
        float tmp2 = 0.0f;
        for (int n = 0; n < nStreams; n++) {
            if (streams[n]->adaptivePacingRateScale > 1.0) {
                tmp1 += streams[n]->adaptivePacingRateScale * streams[n]->targetBitrate;
                tmp2 += streams[n]->targetBitrate;
            }
        }
        if (tmp2 > 0) {
            /*
            * Scale up the packet pacing headroom
            */
            adaptivePacingRateScale = tmp1 / tmp2;
        }

        float pacingBitrate = std::max(getTotalTargetBitrate(), rateRtpAvg);

        pacingBitrate = std::max(50e3f, adjustedPacketPacingHeadroom * adaptivePacingRateScale * pacingBitrate * cyclicPacingGain);
        if (maxTotalBitrate > 0) {
            pacingBitrate = std::min(pacingBitrate, maxTotalBitrate * adjustedPacketPacingHeadroom * cyclicPacingGain);
        }

        if (isEnableRelaxedPacing && getTotalTargetBitrate() > kRelaxedPacingLimitLow * getTotalMaxBitrate()) {
            /*
             * Relax packet pacing when close to rate limited. The pacing rate can be increased
             * by up to a factor MAX_RELAXED_PACING_FACTOR when target bitrate > RELAXED_PACING_LIMIT_LOW * max bitrate
             */
            float nominalRate = getTotalTargetBitrate() / getTotalMaxBitrate();
            float relaxedPacingScale = std::min(1.0f,
                (nominalRate - kRelaxedPacingLimitLow) / (kRelaxedPacingLimitHigh - kRelaxedPacingLimitLow));
            double tmp = std::min(1.0f, 
                                  std::max(1.0f / std::max(1.0f, relaxedPacingFactorScale*kMaxRelaxedPacingFactor), 
                                           1.0f - relaxedPacingScale));
            pacingBitrate /= tmp;
        }

        float tp = (getMss() * 8.0f) / pacingBitrate;
        paceInterval = std::max(kMinPaceInterval, tp);
    }
    paceInterval_ntp = (uint32_t)(paceInterval * 65536); // paceinterval converted to NTP domain (Q16)


    /*
    * Less frequent updates here
    * + Save to queue delay fraction history
    *   used in computeQueueDelayTrend()
    * + Update queueDelayTarget
    */
    if ((time_ntp - lastSlowUpdateT_ntp) >
        kSlowUpdateInterval_ntp) {

        determineActiveStreams(time_ntp);
        float queueDelayNorm = queueDelay / queueDelayTargetMin;

        if (enableSbd) {
            /*
            * Shared bottleneck detection,
            */
            queueDelayNormHist[queueDelayNormHistPtr] = queueDelayNorm;
            queueDelayNormHistPtr = (queueDelayNormHistPtr + 1) % kQueueDelayNormHistSize;

            /*
            * Compute shared bottleneck detection and update queue delay target
            * if queue delta variance is sufficienctly low
            */
            computeSbd();

            /*
            * This function avoids the adjustment of queueDelayTarget when
            * congestion occurs (indicated by high queueDelaydSbdVar and queueDelaySbdSkew)
            */
            float oh = queueDelayTargetMin * (queueDelaySbdMeanSh + sqrt(queueDelaySbdVar));
            if (lossEventRate > 0.002 && queueDelaySbdMeanSh > 0.5 && queueDelaySbdVar < 0.2) {
                queueDelayTarget = std::min(kQueueDelayTargetMax, oh * 1.5f);
            }
            else {
                if (queueDelaySbdVar < 0.2 && queueDelaySbdSkew < 0.05) {
                    queueDelayTarget = std::max(queueDelayTargetMin, std::min(kQueueDelayTargetMax, oh));
                }
            }
            if (oh < queueDelayTarget) {
                queueDelayTarget = std::max(queueDelayTargetMin, std::max(queueDelayTarget * 0.99f, oh));
            }
            else {
                queueDelayTarget = std::max(queueDelayTargetMin, queueDelayTarget * 0.999f);
            }
        }


        maxBytesInFlightHist[maxBytesInFlightHistIx] = maxBytesInFlight;
        maxBytesInFlightHistIx++;
        if (maxBytesInFlightHistIx == kMaxBytesInFlightHistSize) {
            maxBytesInFlightHistIx = 0;
        }

        if (getTotalTargetBitrate() > getTotalMaxBitrate() * 0.95f) {
            /*
            * CWND is allowed to grow considerably larger than bytes in flight
            *  at ramp-up, this to avoid that the ramp-up locks to low rates
            * However, when bitrate is almost max, it is better to constrain CWND
            *  to avoid large queue build up when congestion occurs
            */
            int tmp = maxBytesInFlight;
            for (int n = 0; n < kMaxBytesInFlightHistSize; n++) {
                tmp = std::max(tmp, maxBytesInFlightHist[n]);
            }

            /*
            * Additionally compute updated CWND from totalMaxBitrate and rtt
            * with extra headroom, to avoid that the target bitrates
            * varies unnecessarily near the max rate
            */
            tmp = std::max(tmp, (int)(packetPacingHeadroom * getTotalMaxBitrate() / 8 *
                (sRtt + 0.001f)));

            /*
            * Limit CWND
            */
            cwnd = std::min(cwnd, tmp);
        }

        if (time_ntp - initTime_ntp > 2 * 65536) {
            /*
            * Update cwndMin if isAutoTuneMinCwnd == true
            */
            if (isAutoTuneMinCwnd) {
                float minBitrateSum = 0.0f;
                for (int n = 0; n < nStreams; n++) {
                    minBitrateSum += streams[n]->minBitrate;
                }
                cwndMin = (int)(minBitrateSum / 8.0f * sRtt);
            }

            /*
            * Update max bytes in flight
            */
            maxBytesInFlightPrev = maxBytesInFlight;
            maxBytesInFlight = 0;
        }


        lastSlowUpdateT_ntp = time_ntp;
    }
    cwndRatio = float(getMss()) / cwnd;

    /*
    * Adaptive window headroom reduces the overshoot that can occur when media encoder react slowly to
    * rate changes. The function is to reduce the window headroom when RTT varies a lot and that suppresses
    * extra variations in rate and delay
    * Limited headroom can also be beneficial when link capacity varies.
    */
    if (isEceDetected && isL4s) {
        windowHeadroom = maxWindowHeadroom;
    } else {
        windowHeadroom = kMinWindowHeadroom +
            (maxWindowHeadroom - kMinWindowHeadroom) * latencyDiffCwndScale;
    }

    /*
    * Compute scale factor based on relation between CWND and last known
    * max CWND. Scale factor is relaxed for large cwnd (high bitrates) because 
    * this is most beneficial when cwnd is small.
    */
    float sclI = 1.0;
    float tmp = float(cwnd - cwndI) / std::min(kHighCwndRatio*mss,cwndI);
    tmp *= 8.0f;
    tmp = tmp * tmp;
    sclI = std::max(0.2f, std::min(1.0f, tmp));
    if (cwnd > cwndI && sclI < 1.0f && !(isL4s && isEceDetected)) {
        /*
        * Limit cwnd increase above cwndI if latency varies
        */
        sclI = std::max(0.2f, sclI * latencyDiffCwndScale);
    }

    if (sclI < 1.0f && cwnd < cwndI) {
        /*
        * Still in a near congested state  
        */
        lastCongestionDetectedT_ntp = time_ntp;
    }

    postCongestionScale =
        std::max(0.0f,
            std::min(1.0f,
                float(time_ntp - lastCongestionDetectedT_ntp) /
                (postCongestionDelayRtts * sRtt_ntp)));
    postCongestionScale *= latencyDiffCwndScale;
    /*
    * At very low congestion windows (just a few MSS) the up and down scaling
    * of CWND is scaled down. This is needed as there are just a few packets in flight
    * and the congestion marking this gets more unsteady.
    * The drawback is that reaction to congestion becomes slower.
    * Reducing the MSS when bitrate is low is the best option if fast reaction to congestion
    * is desired
    */
    if (lossEvent) {
        /*
        * Update inflexion point
        */
        updateCwndI(time_ntp);

        /*
        * loss event detected, decrease congestion window
        */
        if (isMaxPolicedCwndUpdateBlocked) {
            cwnd = std::max(cwndMin, (int)(kLossBetaSlow * cwnd));
        }
        else {
            cwnd = std::max(cwndMin, (int)(lossBeta * cwnd));
        }
        lossEvent = false;
        lastCongestionDetectedT_ntp = time_ntp;
        cwndLow = std::min(cwndLow, cwnd);

        wasLossEvent = true;
    }
    else if (ecnCeEvent || virtualCeEvent) {
        /*
        * Update inflexion point
        */
        updateCwndI(time_ntp);
        /*
        * CE event detected, decrease congestion window
        */
        if (ecnCeEvent) {
            if (isL4s) {
                /*
                * L4S backoff
                */
                float backOff = std::max(virtualL4sAlpha, l4sAlpha) / 2.0f;

                /*
                * Reduce backoff if target bitrate is less than RX rate
                */
                if (getTotalTargetBitrate() < getTotalRateAckedMax() * kTotalAckedBitrateFraction) {
                    /*
                    * Reduce backoff to zero if bytes in flight decreases, 
                    * otherwise scale down more carefully to avoid that the queue grows.  
                    */
                    if (bytesInFlight < prevBytesInFlight) {
                        backOff = 0.0f;
                    }
                    else {
                        backOff *= 0.25f;
                    }
                }

                if (queueDelay < queueDelayTarget * 0.25f) {
                    /*
                    * Scale down backoff if close to the last known max
                    * This is complemented with a scale down of the CWND increase
                    * Don't scaledown back off if queueDelay is large
                    */
                    backOff *= sclI;
                }

                if (time_ntp - lastCongestionDetectedT_ntp > 100 * std::max(sRtt, kSrttVirtual) * 65536) {
                    /*
                    * A long time since last congested because link throughput
                    * exceeds max video bitrate.
                    * There is a certain risk that CWND has increased way above
                    * bytes in flight, so we reduce it here to get it better on track
                    * and thus the congestion episode is shortened
                    */
                    cwnd = std::min(cwnd, maxBytesInFlightPrev);
                }
                /*
                * Scale down CWND based on l4sAlpha
                */
                cwnd = std::max(cwndMin, (int)((1.0f - backOff) * cwnd));
            }
            else {
                /* Classic ECN
                * Scale down CWND based on fixed Beta
                */
                cwnd = std::max(cwndMin, (int)(ecnCeBeta * cwnd));
            }
            cwndLow = std::min(cwndLow, cwnd);
            virtualCeEvent = false;
        }
        if (virtualCeEvent) {
            /*
            * Scale down CWND based on virtualL4sAlpha
            */
            float backOff = virtualL4sAlpha / 2.0f;

            /*
            * Reduce backoff if target bitrate rate is less than RX rate
            */
            if (getTotalTargetBitrate() < getTotalRateAckedMax() * kTotalAckedBitrateFraction) {
                /*
                * Reduce backoff to zero if bytes in flight decreases,
                * otherwise scale down more carefully to avoid that the queue grows.
                */
                if (bytesInFlight < prevBytesInFlight) {
                    backOff = 0.0f;
                }
                else {
                    backOff *= 0.25f;
                }
            }

            cwnd = std::max(cwndMin, (int)((1.0f - backOff) * cwnd));
            cwndLow = std::min(cwndLow, cwnd);
        }

        ecnCeEvent = false;
        virtualCeEvent = false;
        lastCongestionDetectedT_ntp = time_ntp;

        wasLossEvent = true;
    }

    if (time_ntp - lastRttT_ntp > sRtt_ntp) {
        if (wasLossEvent)
            lossEventRate = 0.98f * lossEventRate + 0.02f;
        else
            lossEventRate *= 0.98f;
        wasLossEvent = false;
        lastRttT_ntp = time_ntp;
    }

    /*
    * Compute max increment based on bytes acked
    *  but subtract number of CE marked bytes.
    * The increment is scaled down by factor between 1 and 4 depending on how much 
    * latency varies. This gives roughly 2 L4S marked pakets per RTT when queue 
    * delay varies a little (low marking thresholds and reasonably stable access) and 
    * as little as 0.5 marked packets per RTT when queue delay varies much. 
    */
    int bytesAckedMinusCe = bytesNewlyAcked - bytesNewlyAckedCe;
    float increment = bytesAckedMinusCe * cwndRatio / (4.0f - 3.0*latencyDiffCwndScale);

    /*
     * Scale the increment more cautious when close the last
     * know max CWND. This essentially scales the CWND increase so that it can be as
     * small as 0.1MSS per RTT.
    * This downscaling is complemented with a similar downscaling of
    * the CWND back off.
    */
    increment *= sclI;

    /*
    * Reduce increment for very small RTTs
    */
    tmp = std::min(1.0f, sRtt / kSrttVirtual);
    increment *= tmp;

    /*
    * Calculate relative growth of CWND
    */
    float tmp2 = 1.0 + (multiplicativeIncreaseScalefactor * cwnd) / getMss();

    /*
    * Limit multiplicative increase when congestion occured
    * recently
    */
    tmp2 = 1.0 + ((tmp2 - 1.0) * postCongestionScale);
    increment *= tmp2;

    int cwndPrev = cwnd;
    /*
    * Allow the CWND to increase beyond the bytes in flight
    * limited by MAX_BYTES_IN_FLIGHT_HEADROOM
    * Limit increase if max bitrate reached, as there is no point increasing it
    */
    double maxAllowed = getMss() + std::max(maxBytesInFlight, maxBytesInFlightPrev) * bytesInFlightHeadRoom;
    isApplicationLimited = maxAllowed < cwnd;
    int cwndTmp = cwnd + (int)(increment + 0.5f);
    if (cwndTmp <= maxAllowed && getTotalTargetBitrate() < getTotalMaxBitrate()) {
        cwnd = cwndTmp;
    }

    /*
    * Limit to max policed CWND, if applicable
    */
    cwnd = std::min((int)maxPolicedCwnd, cwnd);

    cwnd = std::max(cwndMin, cwnd);

    if (maxTotalBitrate > 0) {
        cwnd = std::min(cwnd, int(maxTotalBitrate * sRtt / 8));
    }

    bytesNewlyAcked = 0;
    bytesNewlyAckedCe = 0;

    /*
    * Compute rate share among streams, take into account that some streams reach the
    * max bitrate, and therefore more is shared among the other streams that
    * have not reached the max bitrate.
    * 1ms extra is addded to sRTT to address a problem that system clocks can have limited
    * accuracy that in turn can lead to a too high media bitrate. It is thus better to slightly over
    * estimate sRtt than under estimate it.
    */

    float rateLeft = 8 * cwnd / std::max(0.001f, std::min(0.2f, sRtt + 0.001f));

    /*
    * Scale down rate slighty when the congestion window is very small compared to mss
    * This helps to avoid unnecessary RTP queue build up
    * Note that at very low bitrates it is necessary to reduce the MTU also
    */
    rateLeft *= 1.0f - std::min(0.2f, std::max(0.0f, cwndRatio - 0.1f));

    /*
    * Scale down based slightly
    */
    rateLeft /= 1.2f;

    /*
    * Compensation for packetization overhead, important when MSS is small
    * This should actually be done per stream but is done here for simplicity
    */
    float overheadScale = getMss() / float(getMss() + kPacketOverhead);
    rateLeft *= overheadScale;
    float prioritySum = 0.0f;
    /*
    * Calculate sum of priorities
    */
    for (int n = 0; n < nStreams; n++) {
        Stream* stream = streams[n];
        stream->isMaxrate = false;
        stream->rateShare = 0.0f;
        if (stream->isActive)
            prioritySum += stream->targetPriority;
    }

    /*
    * Walk through and allocate rates according to priority
    * until nothing left
    */
    while (rateLeft > 1.0f && prioritySum > 0.01f) {
        /*
        * Allocate rates
        */
        for (int n = 0; n < nStreams; n++) {
            Stream* stream = streams[n];
            if (stream->isActive && !stream->isMaxrate) {
                float tmp = rateLeft * stream->targetPriority / prioritySum;
                stream->rateShare += tmp;
            }
        }
        /*
        * Walk through again to see if some rate shares are higher than max bitrate
        * and allocate surplus for next iteration
        */
        rateLeft = 0.0f;
        for (int n = 0; n < nStreams; n++) {
            Stream* stream = streams[n];
            if (stream->rateShare > stream->maxBitrate && !stream->isMaxrate) {
                float tmp = stream->rateShare - stream->maxBitrate;
                rateLeft += tmp;
                stream->rateShare = stream->maxBitrate;
                prioritySum -= stream->targetPriority;
                stream->isMaxrate = true;
            }
        }
    }
}

/*
* Update base OWD (if needed) and return the
* last estimated OWD (without offset compensation)
*/
void ScreamV2Tx::estimateOwd(uint32_t time_ntp) {
    baseOwd = std::min(baseOwd, ackedOwd);
    if (time_ntp - lastBaseOwdAddT_ntp >= kBaseDelayUpdateInterval_ntp) {
        if (enableClockDriftCompensation) {
            /*
            * The clock drift compensation looks at how the baseOwd increases over time
            * and calculates a compensation factor that advanced the sender clock stamps
            * Only positive drift (receiver side is faster) is compensated as negative
            * drift is already handled
            */
            int ptr = baseOwdHistPtr;
            int k = 0;
            uint32_t bw0 = UINT32_MAX;
            for (k = 0; k < kBaseOwdHistSize - 1; k++) {
                if (baseOwdHist[ptr] != UINT32_MAX) {
                    bw0 = baseOwdHist[ptr];
                    ptr = ptr - 1;
                    if (ptr < 0) ptr += kBaseOwdHistSize;
                }
                else
                    break;
            }

            uint32_t bw1 = baseOwd;
            if (k > 0) {
                if ((bw1 > bw0))
                    clockDriftCompensationInc = (bw1 - bw0) / (kBaseDelayUpdateInterval_ntp / 65536 * k);
                else
                    clockDriftCompensationInc = 0;
                clockDriftCompensationInc = std::min(kMaxClockdriftCompensation, clockDriftCompensationInc);
                if (clockDriftCompensation == 0) {
                    /*
                    * Two update periods delayed with compensation so we add one update period worth of
                    * clock drift compensation
                    */
                    clockDriftCompensation += clockDriftCompensationInc * (kBaseDelayUpdateInterval_ntp / 65536);
                }
            }
        }
        baseOwdHistPtr = (baseOwdHistPtr + 1) % kBaseOwdHistSize;
        baseOwdHist[baseOwdHistPtr] = baseOwd;
        lastBaseOwdAddT_ntp = time_ntp;
        baseOwd = UINT32_MAX;
        baseOwdHistMin = UINT32_MAX;
        for (int n = 0; n < kBaseOwdHistSize; n++)
            baseOwdHistMin = std::min(baseOwdHistMin, baseOwdHist[n]);
        /*
        * _Very_ long periods of congestion can cause the base delay to increase
        * with the effect that the queue delay is estimated wrong, therefore we seek to
        * refresh the whole thing by deliberately allowing the network queue to drain
        */
        if (time_ntp - lastBaseDelayRefreshT_ntp > kBaseDelayUpdateInterval_ntp * (kBaseOwdHistSize - 1)) {
            lastBaseDelayRefreshT_ntp = time_ntp;
        }
    }
}

/*
* Get the base one way delay
*/
uint32_t ScreamV2Tx::getBaseOwd() {
    return  std::min(baseOwd, baseOwdHistMin);
}

/*
* Get the queue delay fraction
*/
float ScreamV2Tx::getQueueDelayFraction() {
    return queueDelay / queueDelayTarget;
}

/*
* Compute indicators of shared bottleneck
*/
void ScreamV2Tx::computeSbd() {
    float queueDelayNorm, tmp;
    queueDelaySbdMean = 0.0;
    queueDelaySbdMeanSh = 0.0;
    queueDelaySbdVar = 0.0;
    int ptr = queueDelayNormHistPtr;
    for (int n = 0; n < kQueueDelayNormHistSize; n++) {
        queueDelayNorm = queueDelayNormHist[ptr];
        queueDelaySbdMean += queueDelayNorm;
        if (n >= kQueueDelayNormHistSize - kQueueDelayNormHistSizeSh) {
            queueDelaySbdMeanSh += queueDelayNorm;
        }
        ptr = (ptr + 1) % kQueueDelayNormHistSize;
    }
    queueDelaySbdMean /= kQueueDelayNormHistSize;
    queueDelaySbdMeanSh /= kQueueDelayNormHistSizeSh;

    ptr = queueDelayNormHistPtr;
    for (int n = 0; n < kQueueDelayNormHistSize; n++) {
        queueDelayNorm = queueDelayNormHist[ptr];
        tmp = queueDelayNorm - queueDelaySbdMean;
        queueDelaySbdVar += tmp * tmp;
        queueDelaySbdSkew += tmp * tmp * tmp;
        ptr = (ptr + 1) % kQueueDelayNormHistSize;
    }
    queueDelaySbdVar /= kQueueDelayNormHistSize;
    queueDelaySbdSkew /= kQueueDelayNormHistSize;
}

/*
* true if the queueDelayTarget is increased due to
* detected competing flows
*/
bool ScreamV2Tx::isCompetingFlows() {
    return queueDelayTarget > queueDelayTargetMin;
}

/*
* Determine active streams
*/
void ScreamV2Tx::determineActiveStreams(uint32_t time_ntp) {
    return;
    float surplusBitrate = 0.0f;
    float sumPrio = 0.0;
    bool streamSetInactive = false;
    for (int n = 0; n < nStreams; n++) {
        if (time_ntp - streams[n]->lastFrameT_ntp > 65536 && streams[n]->isActive) {
            streams[n]->isActive = false;
            surplusBitrate += streams[n]->targetBitrate;
            streamSetInactive = true;
        }
        else {
            sumPrio += streams[n]->targetPriority;
        }
    }
    if (streamSetInactive) {
        for (int n = 0; n < nStreams; n++) {
            if (streams[n]->isActive) {
                streams[n]->targetBitrate = std::min(streams[n]->maxBitrate,
                    streams[n]->targetBitrate +
                    surplusBitrate * streams[n]->targetPriority / sumPrio);
            }
        }
    }
}

/*
* Add credit to streams that was not served
*/
void ScreamV2Tx::addCredit(uint32_t time_ntp, Stream* servedStream, int transmittedBytes) {
    /*
    * Add a credit to stream(s) that did not get priority to transmit RTP packets
    */
    if (nStreams == 1)
        /*
        * Skip if only one stream to save CPU
        */
        return;
    int maxCredit = 10 * mss;
    for (int n = 0; n < nStreams; n++) {
        Stream* tmp = streams[n];
        if (tmp != servedStream) {
            int credit = (int)(transmittedBytes * tmp->targetPriority * servedStream->targetPriorityInv);
            if (tmp->rtpQueue->sizeOfQueue() > 0) {
                tmp->credit += credit;
            }
            else {
                tmp->credit += credit;
                if (tmp->credit > maxCredit) {
                    tmp->creditLost += tmp->credit - maxCredit;
                    tmp->credit = maxCredit;
                }
            }
        }
    }
}

/*
* Subtract credit from served stream
*/
void ScreamV2Tx::subtractCredit(uint32_t time_ntp, Stream* servedStream, int transmittedBytes) {
    /*
    * Subtract a credit equal to the number of transmitted bytes from the stream that
    * transmitted a packet
    */
    if (nStreams == 1)
        /*
        * Skip if only one stream to save CPU
        */
        return;
    servedStream->credit = std::max(0, servedStream->credit - transmittedBytes);
}

/*
* Get the prioritized stream
*/
ScreamV2Tx::Stream* ScreamV2Tx::getPrioritizedStream(uint32_t time_ntp) {
    /*
    * Function that prioritizes between streams, this function may need
    * to be modified to handle the prioritization better for e.g
    * FEC, SVC etc.
    */
    if (nStreams == 1)
        /*
        * Skip if only one stream to save CPU
        */
        return streams[0];

    int maxCredit = 1;
    Stream* stream = NULL;
    /*
    * Pick a stream with credit higher or equal to
    * the size of the next RTP packet in queue for the given stream.
    */
    uint32_t maxDiff = 0;
    for (int n = 0; n < nStreams; n++) {
        Stream* tmp = streams[n];
        if (tmp->rtpQueue->sizeOfQueue() == 0) {
            /*
            * Queue empty
            */
        }
        else {
            uint32_t diff = time_ntp - tmp->lastTransmitT_ntp;
            /*
            * Pick stream if it has the highest credit so far
            */
            if (tmp->credit >= maxCredit && diff > maxDiff) {
                stream = tmp;
                maxDiff = diff;
                maxCredit = tmp->credit;
            }
        }
    }
    if (stream != NULL) {
        return stream;
    }
    /*
    * If the above doesn't give a candidate..
    * Pick the stream with the highest priority that also
    * has at least one RTP packet in queue.
    */
    float maxPrio = 0.0;
    for (int n = 0; n < nStreams; n++) {
        Stream* tmp = streams[n];
        float priority = tmp->targetPriority;
        if (tmp->rtpQueue->sizeOfQueue() > 0 && priority > maxPrio) {
            maxPrio = priority;
            stream = tmp;
        }
    }
    return stream;
}

void ScreamV2Tx::calculateQueueDelayTarget(uint32_t time_ntp) {
    if ((expFeature & 0x01) > 0) {
        if (queueDelayAvg > queueDelayTarget / 2.0f) {
            if (nRttsWithLargeQueueDelay == 0) {
                cwndRestoreValue = int(cwnd * 0.8f);
                // This value may need to be adjusted down if loss occurs
            }
            /*
            * Require kNLargeQueueDelayLimit with high qdelay_avg, this prevents that self congestion
            * leads to increased qdelay_target.The cwnd is however reduced because of
            * delay based congestion backoff.The cwndRestoreValue is used to undo this.
            */
            if (nRttsWithLargeQueueDelay > kNLargeQueueDelayLimit) {
                float tmp = queueDelayAvg * 2.0f;
                // Update queueDelayTarget
                queueDelayTarget = std::min(kQueueDelayTargetMax, tmp);
                /* 
                * Restore ref_wnd to undo the ref_wnd decrease caused
                * by delay based backoff.
                */
                cwnd = std::max(cwnd, cwndRestoreValue);
                cwndRestoreValue = 0;
            }
            nRttsWithLargeQueueDelay++;
            lastQueueDelayTargetUpdateT_ntp = time_ntp;
            return;
        }
        nRttsWithLargeQueueDelay = 0;
        if (queueDelayTarget == queueDelayTargetMin) {
            lastQueueDelayTargetUpdateT_ntp = time_ntp;
        } else if (time_ntp - lastQueueDelayTargetUpdateT_ntp >= sRtt_ntp) {
            // Reduce queueDelayTarget
            if (queueDelayAvg < queueDelayTarget * 0.25f)
                queueDelayTarget = std::max(queueDelayTargetMin,
                    queueDelayTarget * kQueueDelayTargetDecayFast);
            else
                queueDelayTarget = std::max(queueDelayTargetMin,
                    queueDelayTarget * kQueueDelayTargetDecaySlow);
            lastQueueDelayTargetUpdateT_ntp = time_ntp;
        }
    }
}

int ScreamV2Tx::getMss() {
    return std::max(mss, prevMss);
}

void ScreamV2Tx::setMssListMinPacketsInFlight(int* mssList_, int nMssListItems_, int minPacketsInFlight_) {
    minPacketsInFlight = minPacketsInFlight_;
    nMssListItems = nMssListItems_;
    memcpy(mssList, mssList_, nMssListItems * sizeof(int));
    mssIndex = nMssListItems - 1;
}

int ScreamV2Tx::getRecommendedMss(uint32_t time_ntp) {
    if (minPacketsInFlight == 0) {
        mssIndex = nMssListItems - 1;
    }
    else {
        /*
        * Compute a max mss given the current cwnd and the min desired packets in flight
        */
        double maxMss = cwnd / ((double)minPacketsInFlight);

        /*
        * Balance against a fixed virtual RTT when RTT is large.
        * The reason is that RTT can inflate at lower throughput due to e.g,
        * serialization delay, increased inter-scheduling time etc.
        */
        maxMss *= std::min(1.0f, kSrttVirtual / sRtt);

        /*
        * Step with a hysteresis to avoid that mss jumps up and down often
        */
        if (maxMss > mssList[mssIndex]) {
            /*
            * Step up only if the preferred mss is higher than the next higher value
            */
            if (time_ntp - lastMssChange_ntp > kMssHoldTime &&
                mssIndex < nMssListItems - 1 &&
                maxMss > mssList[mssIndex + 1]) {
                mssIndex++;
                lastMssChange_ntp = time_ntp;
            }
        }
        else if (maxMss < mssList[mssIndex]) {
            /*
            * Step down only if the preferred mss is higher than the next lower value
            */
            if (mssIndex > 0 && maxMss < mssList[mssIndex - 1]) {
                mssIndex--;
                lastMssChange_ntp = time_ntp;
            }
        }
    }
    return mssList[mssIndex];
}

void ScreamV2Tx::calculateLossRate(bool isLoss) {
    /*
    * lossRate averaging time is set to min(2*RTT, lossRateThreshold/4)
    */
    float alpha = std::min(kLossRateThreshold / 4.0f, mss / float(cwnd) / 2);

    float tmp = 0.0f;
    if (isLoss) {
        tmp = 1.0f;
    }
    lossRate = (1.0f - alpha) * lossRate + alpha * tmp;
}

void ScreamV2Tx::setLossEvent() {
    if (lossRate > kLossRateThreshold || queueDelayAvg > queueDelayTarget / 4.0f) {
        lossEvent = true;
        /*
        * Rate policers are characterized by that they cause large amounts of lost
        * packets when the policing rate is exceeded. In additon, little congestion
        * signals in terms of increased delay is seen. This function sets a limit
        * to the congestion window when policer drops are detected.
        * The function is experimental, use at your own risk.
        */
        if (enableRatePolicerProtection &&
            lossRate > kPolicerLossRateThreshold &&
            queueDelayAvg < queueDelayTarget / 4.0f) {
            if (!isMaxPolicedCwndUpdateBlocked) {
                maxPolicedCwnd = (cwnd + cwndI) * kBetaLossPolicer / 2;
                isMaxPolicedCwndUpdateBlocked = true;
            }
        }
        else {
            isMaxPolicedCwndUpdateBlocked = false;
        }
    }
}

