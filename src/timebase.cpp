#include "timebase.h"
#include <climits>
#include <stdexcept>

int64_t av_rescale_rnd(int64_t a, int64_t b, int64_t c, enum AVRounding rnd) {
    if (c <= 0 || b < 0) {
        return 0;
    }

    const bool negative = (a < 0);
    if (negative) {
        rnd = static_cast<enum AVRounding>(rnd ^ ((rnd >> 1) & 1));
    }

    const uint64_t ua = negative
        ? (a == INT64_MIN ? (static_cast<uint64_t>(INT64_MAX) + 1ULL) : static_cast<uint64_t>(-a))
        : static_cast<uint64_t>(a);
    const uint64_t ub = static_cast<uint64_t>(b);
    const uint64_t uc = static_cast<uint64_t>(c);

    uint64_t r = 0;
    if (rnd == AV_ROUND_NEAR_INF) {
        r = uc / 2;
    }
    else if (rnd & 1) {
        r = uc - 1;
    }

    uint64_t result = 0;
    if (ub <= static_cast<uint64_t>(INT_MAX) && uc <= static_cast<uint64_t>(INT_MAX)) {
        result = (ua / uc) * ub + ((ua % uc) * ub + r) / uc;
    }
    else {
        const uint64_t a0 = ua & 0xFFFFFFFFULL;
        const uint64_t a1 = ua >> 32;
        const uint64_t b0 = ub & 0xFFFFFFFFULL;
        const uint64_t b1 = ub >> 32;

        const uint64_t p0 = a0 * b0;
        const uint64_t p1 = a0 * b1;
        const uint64_t p2 = a1 * b0;
        const uint64_t p3 = a1 * b1;

        const uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
        uint64_t lo = (p0 & 0xFFFFFFFFULL) | (mid << 32);
        uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);

        lo += r;
        if (lo < r) {
            hi++;
        }

        uint64_t rem = hi % uc;
        uint64_t quot = 0;
        for (int i = 63; i >= 0; i--) {
            rem = (rem << 1) | ((lo >> i) & 1ULL);
            quot <<= 1;
            if (rem >= uc) {
                rem -= uc;
                quot++;
            }
        }
        result = quot;
    }

    if (negative) {
        if (result >= static_cast<uint64_t>(INT64_MAX) + 1ULL) {
            return INT64_MIN;
        }
        return -static_cast<int64_t>(result);
    }
    return static_cast<int64_t>(result);
}

int64_t av_rescale(int64_t a, int64_t b, int64_t c) {
    return av_rescale_rnd(a, b, c, AV_ROUND_NEAR_INF);
}

int64_t av_rescale_q_rnd(int64_t a, AVRational bq, AVRational cq,
                         enum AVRounding rnd)
{
    int64_t b = bq.num * (int64_t)cq.den;
    int64_t c = cq.num * (int64_t)bq.den;
    return av_rescale_rnd(a, b, c, rnd);
}

int64_t av_rescale_q(int64_t a, AVRational bq, AVRational cq)
{
    return av_rescale_q_rnd(a, bq, cq, AV_ROUND_NEAR_INF);
}
