package dev.note4.companion

import org.json.JSONObject
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.File
import java.util.ArrayDeque
import java.util.concurrent.Executor

class PhoneResourceGatewayTest {
    private class FakeClient(vararg results: ResourceFetchResult) : ResourceHttpClient {
        val results = ArrayDeque(results.toList())
        var calls = 0
        override fun fetch(request: ResourceGatewayProtocol.Request): ResourceFetchResult {
            calls++
            return results.removeFirst()
        }
    }

    private val directExecutor = Executor { it.run() }

    @Test fun requestCodecMatchesFirmwareVector() {
        val vector = goldenVector("public_test_document_v1_resource_request")
        val header = vector.getJSONObject("header")
        val payload = ResourceGatewayProtocol.encodeRequest(defaultRequest())
        assertEquals(vector.getString("payload_hex"), CompanionProtocol.hex(payload))
        assertEquals(defaultRequest(), ResourceGatewayProtocol.decodeRequest(payload))
        val frame = CompanionProtocol.encode(
            CompanionProtocol.Header(
                messageClass = CompanionProtocol.MessageClass.fromWire(header.getInt("message_class"))!!,
                flags = header.getInt("flags"),
                messageType = header.getInt("message_type"),
                requestId = header.getLong("request_id"),
                sequence = header.getLong("sequence"),
            ),
            payload,
        )
        assertEquals(vector.getString("frame_hex"), CompanionProtocol.hex(frame))
        assertEquals(ResourceGatewayProtocol.MESSAGE_TYPE, header.getInt("message_type"))
        assertEquals(
            CompanionProtocol.FLAG_ACK_REQUESTED or CompanionProtocol.FLAG_RETRIABLE,
            header.getInt("flags"),
        )

        val response = ResourceGatewayProtocol.Response(
            ResourceGatewayProtocol.Status.SUCCESS,
            ResourceGatewayProtocol.ContentType.TEXT_PLAIN_UTF8,
            "ok\n".toByteArray(),
        )
        val encoded = ResourceGatewayProtocol.encodeResponse(response)
        assertEquals("01800100000280010001038003006f6b0a", CompanionProtocol.hex(encoded))
        val decoded = ResourceGatewayProtocol.decodeResponse(encoded)!!
        assertEquals(response.status, decoded.status)
        assertArrayEquals(response.body, decoded.body)
    }

    @Test fun successIsBoundedAndDuplicateUsesStoredResult() {
        val client = FakeClient(ResourceFetchResult.Success("text/plain", "document".toByteArray()))
        val gateway = PhoneResourceGateway(client, directExecutor)
        val first = mutableListOf<ByteArray>()
        gateway.handle(requestFrame(7, 1), authorized = true, first::add)
        assertEquals(1, client.calls)
        assertEquals(ResourceGatewayProtocol.Status.SUCCESS, decodeResponse(first.single()).status)

        val duplicate = mutableListOf<ByteArray>()
        gateway.handle(requestFrame(7, 2), authorized = true, duplicate::add)
        assertEquals(1, client.calls)
        val decodedFrame = CompanionProtocol.decode(duplicate.single()) as
            CompanionProtocol.DecodeResult.Success
        assertEquals(2, decodedFrame.frame.header.sequence)
        assertEquals(ResourceGatewayProtocol.Status.SUCCESS,
            ResourceGatewayProtocol.decodeResponse(decodedFrame.frame.payload)!!.status)
    }

    @Test fun offlineResultCanRetryWithoutChangingRequestIdentity() {
        val client = FakeClient(
            ResourceFetchResult.Offline,
            ResourceFetchResult.Success("text/plain", "recovered".toByteArray()),
        )
        val gateway = PhoneResourceGateway(client, directExecutor)
        val responses = mutableListOf<ByteArray>()
        gateway.handle(requestFrame(9, 1), authorized = true, responses::add)
        assertEquals(ResourceGatewayProtocol.Status.PHONE_OFFLINE,
            decodeResponse(responses.removeFirst()).status)
        gateway.handle(requestFrame(9, 2), authorized = true, responses::add)
        assertEquals(2, client.calls)
        assertEquals(ResourceGatewayProtocol.Status.SUCCESS,
            decodeResponse(responses.single()).status)
    }

    @Test fun authorizationUnsupportedAndRequestIdCollisionDoNotFetch() {
        val client = FakeClient(ResourceFetchResult.Success("text/plain", byteArrayOf(1)))
        val gateway = PhoneResourceGateway(client, directExecutor)
        val responses = mutableListOf<ByteArray>()
        gateway.handle(requestFrame(1, 1), authorized = false, responses::add)
        assertEquals(ResourceGatewayProtocol.Status.NOT_AUTHORIZED,
            decodeResponse(responses.removeFirst()).status)

        gateway.handle(requestFrame(2, 1, capability = 99), authorized = true, responses::add)
        assertEquals(ResourceGatewayProtocol.Status.UNSUPPORTED_CAPABILITY,
            decodeResponse(responses.removeFirst()).status)

        gateway.handle(requestFrame(3, 1), authorized = true, responses::add)
        assertEquals(1, client.calls)
        gateway.handle(requestFrame(3, 2, maximumBytes = 1024), authorized = true, responses::add)
        assertEquals(ResourceGatewayProtocol.Status.INVALID_RESPONSE,
            decodeResponse(responses.last()).status)
        assertEquals(1, client.calls)
    }

    @Test fun bodyReaderRejectsOneByteBeyondBoundary() {
        assertEquals(2048, BoundedBodyReader.read(
            ByteArrayInputStream(ByteArray(2048)), 2048,
        )!!.size)
        assertNull(BoundedBodyReader.read(ByteArrayInputStream(ByteArray(2049)), 2048))
    }

    private fun defaultRequest(
        capability: Int = 1,
        maximumBytes: Int = 2048,
    ) = ResourceGatewayProtocol.Request(capability, maximumBytes, 10_000, 0, true)

    private fun requestFrame(
        requestId: Long,
        sequence: Long,
        capability: Int = 1,
        maximumBytes: Int = 2048,
    ): CompanionProtocol.Frame = CompanionProtocol.Frame(
        CompanionProtocol.Header(
            messageClass = CompanionProtocol.MessageClass.COMMAND,
            flags = CompanionProtocol.FLAG_ACK_REQUESTED or CompanionProtocol.FLAG_RETRIABLE,
            messageType = ResourceGatewayProtocol.MESSAGE_TYPE,
            requestId = requestId,
            sequence = sequence,
        ),
        ResourceGatewayProtocol.encodeRequest(defaultRequest(capability, maximumBytes)),
    )

    private fun goldenVector(name: String): JSONObject {
        val start = File(System.getProperty("user.dir") ?: ".").canonicalFile
        val file = generateSequence(start) { it.parentFile }
            .map { File(it, "protocol/golden-vectors.json") }
            .firstOrNull { it.isFile }
            ?: listOf(
                File("protocol/golden-vectors.json"),
                File("../protocol/golden-vectors.json"),
                File("../../protocol/golden-vectors.json"),
            ).firstOrNull { it.isFile }
            ?: error("Could not locate protocol/golden-vectors.json from $start")
        val vectors = JSONObject(file.readText()).getJSONArray("vectors")
        return (0 until vectors.length())
            .map { vectors.getJSONObject(it) }
            .firstOrNull { it.getString("name") == name }
            ?: error("Missing golden vector: $name")
    }

    private fun decodeResponse(frame: ByteArray): ResourceGatewayProtocol.Response {
        val decoded = CompanionProtocol.decode(frame) as CompanionProtocol.DecodeResult.Success
        assertTrue(decoded.frame.header.flags and CompanionProtocol.FLAG_RESPONSE != 0)
        return ResourceGatewayProtocol.decodeResponse(decoded.frame.payload)!!
    }
}
