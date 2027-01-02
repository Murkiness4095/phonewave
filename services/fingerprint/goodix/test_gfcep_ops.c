/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "goodix-worker-ops.h"
#include <assert.h>
#include <errno.h>
#include <string.h>

struct fixture {
    unsigned step, releases, finishes, cleared, resets, captures, comparisons, saves, removals;
    uint32_t gid, id, decoy, detail;
    unsigned detector_attempts, detector_resets, detector_busy;
    int detector_status, detector_reset_status;
    bool predetect, detected;
    int reset_status, exposure_status, capture_status, add_status, match_status, enrollment_status, save_status;
    bool awake, exposure_set, enroll, cancel, enrolled, no_broker, spmt_failed;
};

static int exchange(void *data, uint32_t *p, size_t size)
{
    struct fixture *f = data;
    assert(goodix_wire_valid(p, size));
    switch (100 * (p[1] - 1000) + p[2]) {
    case 209:
        assert(size == 28);
        f->awake = true;
        break;
    case 345:
        assert(f->awake && f->resets == 1 && size == 28 && p[4] == 1 && !p[5] && !p[6]);
        f->exposure_set = true;
        return f->exposure_status;
    case 201:
        assert(size == 44);
        assert(f->detector_attempts > f->detector_busy && "detect before detector initialization");
        f->detected = true;
        p[7] = 5;
        break;
    case 202:
        if (size == 28) {
            assert(f->awake && f->predetect && !f->detected);
            assert(!p[4] && !p[5] && !p[6]);
            assert(f->detector_attempts == f->detector_resets);
            if (++f->detector_attempts <= f->detector_busy) return 0x458;
            return f->detector_status;
        }
        assert(size == 288 && f->detected);
        break;
    case 100:
        assert(size == 40 && p[9] == 1);
        p[9] = !f->spmt_failed;
        break;
    case 0:
        assert(size == 288 && p[7] == GOODIX_NATIVE_GROUP);
        assert(!strcmp((const char *)p + 0x20, "/data/vendor/goodix/cepheus"));
        break;
    case 7:
        p[7] = 1 + f->enrolled;
        p[8] = GOODIX_NATIVE_GROUP;
        p[18] = 77;
        if (f->enrolled) {
            p[9] = GOODIX_NATIVE_GROUP;
            p[19] = 88;
        }
        break;
    case 2:
        assert(f->enroll && size == 40);
        p[8] = 1234;
        break;
    case 3:
        assert(f->enroll && size == 108 && p[7] == GOODIX_NATIVE_GROUP);
        for (size_t i = 0; i < GOODIX_HAT_SIZE; i++) assert(((const uint8_t *)p)[0x21 + i] == 0xa5);
        return f->enrollment_status;
    case 4:
        f->cleared++;
        break;
    case 9:
        assert(f->step == f->captures * 2 && p[7] == GOODIX_NATIVE_GROUP && p[8] == 88);
        f->saves++;
        f->enrolled = true;
        return f->save_status;
    case 6:
        assert(f->enrolled && p[7] == GOODIX_NATIVE_GROUP && p[8] == 88);
        f->removals++;
        f->enrolled = false;
        break;
    case 101:
        assert(size == 44);
        if (f->add_status) {
            int s = f->add_status;
            f->add_status = 0;
            return s;
        }
        p[7] = GOODIX_NATIVE_GROUP;
        p[8] = 88;
        break;
    case 1:
        assert(size == 40 && p[7] == GOODIX_NATIVE_GROUP);
        break;
    case 203:
        assert(f->awake && f->exposure_set);
        assert(size == 40 && p[7] == 0 && p[8] == (f->enroll ? 1u : 2u));
        f->exposure_set = false;
        f->captures++;
        return f->capture_status;
    case 102:
        assert(size == 132);
        f->comparisons++;
        assert(p[7] == 0 && p[9] == 1);
        assert(((const uint8_t *)p)[0x58] == 2);
        p[11] = f->gid;
        p[12] = f->id;
        p[13] = f->decoy;
        p[14] = f->detail;
        return f->match_status;
    case 211:
        f->finishes++;
        break;
    case 8:
        f->releases++;
        break;
    case 200:
        f->predetect = true;
        break;
    case 208:
        f->awake = false;
        break;
    default:
        assert(!"unexpected command");
    }
    return 0;
}

static int reset(void *data)
{
    struct fixture *f = data;
    if (!f->detected) {
        assert(f->awake && f->detector_attempts == f->detector_resets + 1);
        f->detector_resets++;
        return f->detector_reset_status;
    }
    assert(f->awake && f->step && !f->exposure_set);
    f->resets++;
    return f->reset_status;
}

static int control(void *data, char *line, size_t size, int timeout)
{
    struct fixture *f = data;
    (void)timeout;
    assert(size >= sizeof("capture"));
    assert(f->step < 4);
    strcpy(line, (f->step++ & 1) ? (f->cancel ? "cancel" : "finish") : "capture");
    return 0;
}

static int authorize(void *data, uint64_t challenge, uint8_t token[GOODIX_HAT_SIZE])
{
    struct fixture *f = data;
    assert(f->enroll && challenge == 1234);
    memset(token, 0xa5, GOODIX_HAT_SIZE);
    return 0;
}

static struct goodix_worker operate(struct fixture *f, int want)
{
    FILE *records = tmpfile();
    assert(records);
    struct goodix_worker w = {
        .context = f, .exchange = exchange, .reset = reset, .control = control, .records = records,
        .authorize = f->no_broker ? NULL : authorize,
    };
    assert(!goodix_worker_prepare(&w));
    assert(w.calibration_state == !f->spmt_failed);
    assert(goodix_worker_operate(&w, f->enroll ? "enroll" : "verify", 0) == want);
    assert(w.sleeping && f->finishes == !f->enroll && f->cleared == f->enroll);
    assert(f->releases == !(f->enrollment_status || f->no_broker));
    fclose(records);
    return w;
}

static void test_detector_init(void)
{
    const struct {
        unsigned busy;
        int status, reset_status, want;
        unsigned attempts, resets;
    } cases[] = {
        {0, 0, 0, 0, 1, 0},
        {3, 0, 0, 0, 4, 3},
        {4, 0, 0, 0x458, 4, 3},
        {0, 0x471, 0, 0x471, 1, 0},
        {0, -EIO, 0, -EIO, 1, 0},
        {1, 0, -EIO, -EIO, 1, 1},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct fixture f = {
            .detector_busy = cases[i].busy,
            .detector_status = cases[i].status,
            .detector_reset_status = cases[i].reset_status,
        };
        struct goodix_worker w = {.context = &f, .exchange = exchange, .reset = reset};
        assert(goodix_worker_prepare(&w) == cases[i].want);
        assert(f.detector_attempts == cases[i].attempts && f.detector_resets == cases[i].resets);
        assert(w.initialized == !cases[i].want && f.detected == w.initialized);
    }
}

int main(void)
{
    test_detector_init();

    struct fixture f = {.gid = GOODIX_NATIVE_GROUP, .id = 77};
    struct goodix_worker w = operate(&f, 0);
    assert(w.identifier == 77 && w.code == 0);

    f = (struct fixture){.gid = GOODIX_NATIVE_GROUP, .id = 77, .spmt_failed = true};
    w = operate(&f, 0);
    assert(w.identifier == 77 && w.code == 0);

    f = (struct fixture){.gid = GOODIX_NATIVE_GROUP, .id = 99, .decoy = 77};
    w = operate(&f, -EPROTO);
    assert(w.identifier == 0);
    f = (struct fixture){.gid = 1, .id = 77};
    w = operate(&f, -EPROTO);
    assert(w.identifier == 0);

    f = (struct fixture){.match_status = 0x3f0};
    w = operate(&f, 0);
    assert(w.identifier == 0 && w.code == 1);
    f = (struct fixture){.match_status = 1141, .gid = GOODIX_NATIVE_GROUP, .id = 77};
    w = operate(&f, 0);
    assert(w.identifier == 0 && w.code == 3);
    f = (struct fixture){.match_status = 0x3f0, .detail = 0x3f5};
    w = operate(&f, 0);
    assert(w.identifier == 0 && w.code == 3);
    f = (struct fixture){.match_status = 0x471};
    w = operate(&f, 0x471);
    assert(w.identifier == 0);
    f = (struct fixture){.capture_status = 0x448};
    w = operate(&f, 0);
    assert(f.captures == 1 && !f.comparisons && w.identifier == 0 && w.code == 3);

    f = (struct fixture){.enroll = true, .reset_status = -EIO};
    w = operate(&f, -EIO);
    assert(f.resets == 1 && !f.exposure_set && !f.captures && !f.saves && w.identifier == 0);

    f = (struct fixture){.enroll = true, .exposure_status = 1120};
    w = operate(&f, 1120);
    assert(!f.captures && !f.saves && w.identifier == 0);

    f = (struct fixture){.enroll = true, .no_broker = true};
    w = operate(&f, -ENOKEY);
    assert(!f.captures && !f.saves && w.identifier == 0);
    f = (struct fixture){.enroll = true, .enrollment_status = 1059};
    w = operate(&f, 1059);
    assert(!f.captures && !f.saves && w.identifier == 0);
    f = (struct fixture){.enroll = true, .cancel = true};
    w = operate(&f, -ECANCELED);
    assert(f.captures == 1 && !f.saves && w.identifier == 0);
    f = (struct fixture){.enroll = true, .save_status = -EIO};
    w = operate(&f, -EIO);
    assert(f.saves == 1 && f.removals == 1 && !f.enrolled && w.identifier == 0);
    f = (struct fixture){.enroll = true, .save_status = -ECANCELED};
    w = operate(&f, -ECANCELED);
    assert(f.removals == 1 && !f.enrolled && w.identifier == 0);
    f = (struct fixture){.enroll = true, .add_status = 1154};
    w = operate(&f, 0);
    assert(f.captures == 2 && f.saves == 1 && w.identifier == 88);
    f = (struct fixture){.enroll = true, .add_status = 1059};
    w = operate(&f, 1059);
    assert(f.captures == 1 && !f.saves && w.identifier == 0);
    f = (struct fixture){.enroll = true};
    w = operate(&f, 0);
    assert(f.captures == 1 && f.saves == 1 && w.identifier == 88);
    return 0;
}
