package com.corpuscore.colibri

import org.junit.jupiter.api.Assertions.assertTrue
import org.junit.jupiter.api.Assertions.fail
import org.junit.jupiter.api.Test
import java.io.File

/**
 * `Colibri.decodeProof`: stored proofs decode into JSON objects with a
 * C4Request's fields; bytes that aren't a valid proof throw with the C core's
 * reason.
 */
class DecodeProofTest {
    private val testDataBaseDir = File("../../test/data") // Relative to bindings/kotlin/lib module

    /** Every stored `.ssz` that decodes as a whole proof, with its bytes. */
    private fun decodableProofs(): List<Pair<File, ByteArray>> =
        testDataBaseDir.walkTopDown()
            .filter { it.isFile && it.extension == "ssz" }
            .sortedBy { it.path }
            .map { it to it.readBytes() }
            .filter { (_, bytes) ->
                try {
                    Colibri.decodeProof(bytes); true
                } catch (e: ColibriException) {
                    false // sub-proofs and other SSZ objects are no whole proof
                }
            }
            .toList()

    private fun rejection(bytes: ByteArray): String =
        try {
            Colibri.decodeProof(bytes)
            fail<String>("expected a rejected proof")
        } catch (e: ColibriException) {
            e.message ?: ""
        }

    @Test
    fun storedProofsDecodeIntoJsonObjects() {
        val proofs = decodableProofs()
        assertTrue(proofs.isNotEmpty(), "no stored proof decoded")
        for ((file, bytes) in proofs) {
            val decoded = Colibri.decodeProof(bytes)
            for (field in listOf("data", "proof"))
                assertTrue(decoded.has(field), "${file.path}: no $field")
        }
    }

    @Test
    fun invalidBytesThrowWithReason() {
        assertTrue(rejection(ByteArray(0)).startsWith("Invalid proof: "))
        assertTrue(rejection(ByteArray(5) { 0xff.toByte() }).startsWith("Unknown proof format: "))
        for ((file, bytes) in decodableProofs()) {
            val reason = rejection(bytes.copyOf(bytes.size / 2))
            assertTrue(reason.startsWith("Invalid proof: "), "${file.path}: half of it gave $reason")
        }
    }
}
