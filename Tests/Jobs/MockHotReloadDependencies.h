#pragma once

#include "Jobs/HotReloadTasks.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

namespace GameEngine::Tests {

/**
 * @brief Mock compiler for testing that simulates successful compilation
 */
class MockCompiler : public Jobs::ICompiler {
public:
    explicit MockCompiler(bool shouldSucceed = true, int simulatedDelayMs = 10)
        : m_ShouldSucceed(shouldSucceed), m_SimulatedDelayMs(simulatedDelayMs) {}

    CompilationResult compile(const String& assemblyPath, const std::atomic<bool>* /*cancelRequested*/) override {
        // Simulate compilation time
        std::this_thread::sleep_for(std::chrono::milliseconds(m_SimulatedDelayMs));

        CompilationResult result;
        result.success = m_ShouldSucceed;
        
        if (m_ShouldSucceed) {
            result.output = "Mock compilation successful for " + assemblyPath;
            result.warnings.push_back("Mock warning: Unused variable");
        } else {
            result.output = "Mock compilation failed for " + assemblyPath;
            result.errors.push_back("Mock error: Syntax error on line 42");
        }
        
        return result;
    }
    
    void setShouldSucceed(bool shouldSucceed) { m_ShouldSucceed = shouldSucceed; }
    void setSimulatedDelay(int delayMs) { m_SimulatedDelayMs = delayMs; }

private:
    bool m_ShouldSucceed;
    int m_SimulatedDelayMs;
};

// The PE/COFF fields that the hot-reload preparation checks.
constexpr size_t kDosHeaderBytes = 64;           // the MS-DOS header; e_lfanew is its last field
constexpr size_t kPeSignatureOffsetField = 60;   // e_lfanew: the file offset of the PE signature, little-endian
constexpr size_t kPeSignatureBytes = 4;          // two letters, then two zero bytes
constexpr size_t kPeSignatureFirstZeroByte = 2;  // the index of the first zero byte in the signature
constexpr size_t kCoffFileHeaderBytes = 20;      // the COFF file header that follows the signature

// Writes e_lfanew, the file offset of the PE signature, in little-endian order.
inline void WritePeSignatureOffset(std::vector<uint8_t>& bytes, uint32_t signatureOffset) {
    for (size_t byteIndex = 0; byteIndex < sizeof(signatureOffset); ++byteIndex) {
        bytes[kPeSignatureOffsetField + byteIndex] = static_cast<uint8_t>(signatureOffset >> (8 * byteIndex));
    }
}

/**
 * @brief A file that passes the preparation's checks: an MS-DOS header, the PE signature
 * directly after it, and a COFF file header of zeros.
 */
inline std::vector<uint8_t> MakeMinimalPortableExecutable() {
    std::vector<uint8_t> bytes(kDosHeaderBytes + kPeSignatureBytes + kCoffFileHeaderBytes, 0);
    bytes[0] = 'M';
    bytes[1] = 'Z';
    WritePeSignatureOffset(bytes, static_cast<uint32_t>(kDosHeaderBytes));
    bytes[kDosHeaderBytes] = 'P';
    bytes[kDosHeaderBytes + 1] = 'E';
    return bytes;
}

/**
 * @brief Mock assembly loader for testing: returns the same bytes for every path
 */
class MockAssemblyLoader : public Jobs::IAssemblyLoader {
public:
    MockAssemblyLoader() : m_Bytes(MakeMinimalPortableExecutable()) {}
    explicit MockAssemblyLoader(std::vector<uint8_t> bytes) : m_Bytes(std::move(bytes)) {}

    std::vector<uint8_t> loadAssemblyBytes(const String& /*assemblyPath*/) override {
        return m_Bytes;
    }

private:
    std::vector<uint8_t> m_Bytes;
};

} // namespace GameEngine::Tests
