#ifndef AWS_IOT_H
#define AWS_IOT_H

#include <Arduino.h>
#include <time.h>

// AWS IoT Core client, mirroring core-main-fw lib/AO_AWSManager's protocol:
//   thing "<env>-device_<id>", mTLS on 8883, subscribe jobs/notify-next AND
//   jobs/$next/get/accepted, connect-time jobs flush via $next/get pulls,
//   job updates {jobId,status,expectedVersion}, 60s heartbeat to
//   <env>/info/<org>/<id>, events to <env>/event/<org>/<id>.
// Additions over the mainboard: an MQTT LWT ("connectionLost" event, paired
// with "connectionRestored" on connect), and the flush FORWARDS queued jobs
// to the command queue instead of rejecting them (a camera must apply a
// setCameraConfig that arrived while it was offline).
//
// A dedicated FreeRTOS task exclusively owns the PubSubClient; everyone else
// talks through publishQueue/commandQueue (no mutexes).
namespace AwsIot {

enum class JobOutcome : uint8_t { SUCCEEDED, FAILED, REJECTED, IN_PROGRESS };

bool start(); // spawns the task; false if identity/certs missing
void stop();  // graceful shutdown (blocks until the task exits)
bool isConnected();

// Free the MQTT TLS context so a heap-tight upload can handshake; reconnect
// (and re-flush jobs) on resume(). Blocks briefly until the task acks.
void pauseForUpload();
void resume();

// Enqueue the imageUploaded event (called by the uploader after confirm).
void publishImageUploaded(const char *key, size_t size, uint16_t width, uint16_t height,
                          time_t takenAt);

// Report a job result; while flushing this also pulls the next queued job.
void reportJobResult(const char *jobId, int32_t expectedVersion, JobOutcome outcome);

} // namespace AwsIot

#endif // AWS_IOT_H
