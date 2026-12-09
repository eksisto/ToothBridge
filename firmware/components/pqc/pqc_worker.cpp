#include "pqc_worker.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/idf_additions.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pqc.h"

namespace toothpaste {

namespace {

constexpr char TAG[] = "PQCWorker";

// ML-DSA sign is the largest operation at ~78.3 KiB; 96 KiB leaves margin.
constexpr uint32_t kWorkerStackBytes = 96 * 1024;

enum class Op : uint8_t {
    kMldsaKeypair,
    kMldsaSign,
    kMldsaVerify,
};

// Requests are passed by pointer: the caller blocks on s_done until the
// worker has written rc, so the stack storage stays alive.
struct Request {
    Op op;
    uint8_t* pk;
    uint8_t* sk;
    uint8_t* outSig;
    size_t* outSigLen;
    const uint8_t* inSig;
    size_t inSigLen;
    const uint8_t* msg;
    size_t msgLen;
    int rc;
};

QueueHandle_t s_queue = nullptr;
SemaphoreHandle_t s_done = nullptr;
SemaphoreHandle_t s_lock = nullptr;
TaskHandle_t s_task = nullptr;

void workerTask(void*)
{
    Request* req = nullptr;
    for (;;) {
        if (xQueueReceive(s_queue, &req, portMAX_DELAY) != pdTRUE || req == nullptr) {
            continue;
        }

        switch (req->op) {
        case Op::kMldsaKeypair:
            req->rc = pqc_mldsa65_keypair(req->pk, req->sk);
            break;
        case Op::kMldsaSign:
            req->rc = pqc_mldsa65_sign(req->outSig, req->outSigLen, req->msg,
                                       req->msgLen, req->sk);
            break;
        case Op::kMldsaVerify:
            req->rc = pqc_mldsa65_verify(req->inSig, req->inSigLen, req->msg,
                                         req->msgLen, req->pk);
            break;
        default:
            req->rc = -1;
            break;
        }
        // Printed after every operation, which is once or twice per handshake:
        // the 96 KiB budget was measured on the host, and an Xtensa -Os build
        // lays the frame out differently. This is the only way to see the real
        // headroom without a debugger; if it ever drops below 8 KiB the stack
        // has to grow (B04-O5).
        ESP_LOGI(TAG, "stack headroom after op %d: %u bytes", (int)req->op,
                 (unsigned)uxTaskGetStackHighWaterMark(nullptr));
        xSemaphoreGive(s_done);
    }
}

int run(Request& request)
{
    if (s_queue == nullptr || s_done == nullptr || s_lock == nullptr) return -1;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return -1;

    Request* ptr = &request;
    if (xQueueSend(s_queue, &ptr, portMAX_DELAY) != pdTRUE) {
        xSemaphoreGive(s_lock);
        return -1;
    }
    xSemaphoreTake(s_done, portMAX_DELAY);
    xSemaphoreGive(s_lock);
    return request.rc;
}

}  // namespace

bool pqcWorkerInit()
{
    if (s_task != nullptr) return true;

    s_queue = xQueueCreate(4, sizeof(Request*));
    s_done = xSemaphoreCreateBinary();
    s_lock = xSemaphoreCreateMutex();
    if (s_queue == nullptr || s_done == nullptr || s_lock == nullptr) return false;

    BaseType_t rc = xTaskCreatePinnedToCoreWithCaps(
        workerTask, "PqcWorker", kWorkerStackBytes, nullptr, 2, &s_task, 0,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rc != pdPASS) {
        s_task = nullptr;
        return false;
    }
    return true;
}

int pqcWorkerMldsaKeypair(uint8_t* pk, uint8_t* sk)
{
    Request req{};
    req.op = Op::kMldsaKeypair;
    req.pk = pk;
    req.sk = sk;
    return run(req);
}

int pqcWorkerMldsaSign(uint8_t* sig, size_t* sigLen,
                       const uint8_t* msg, size_t msgLen,
                       const uint8_t* sk)
{
    Request req{};
    req.op = Op::kMldsaSign;
    req.outSig = sig;
    req.outSigLen = sigLen;
    req.msg = msg;
    req.msgLen = msgLen;
    req.sk = const_cast<uint8_t*>(sk);
    return run(req);
}

int pqcWorkerMldsaVerify(const uint8_t* sig, size_t sigLen,
                         const uint8_t* msg, size_t msgLen,
                         const uint8_t* pk)
{
    Request req{};
    req.op = Op::kMldsaVerify;
    req.inSig = sig;
    req.inSigLen = sigLen;
    req.msg = msg;
    req.msgLen = msgLen;
    req.pk = const_cast<uint8_t*>(pk);
    return run(req);
}

}  // namespace toothpaste
