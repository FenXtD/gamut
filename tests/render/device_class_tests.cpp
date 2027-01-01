// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/render/device_class.hpp"

#include <ostream> // doctest prints std::string_view through it (MSVC 14.52)

using namespace gamut::render;

namespace {
DeviceClass phone(const char* gpu, std::uint32_t ram_mb = 8192) {
    return classify_device({gpu, true, ram_mb, true}, QualityTier::Medium);
}
} // namespace

TEST_CASE("device class: phone GPU families map to tiers") {
    // Entry level (the "runs on anything" floor).
    CHECK(phone("vulkan (Mali-G52 MC2, Mali-G52 MC2)").tier == QualityTier::Low);
    CHECK(phone("vulkan (Mali-G57 MC2)").tier == QualityTier::Low);
    CHECK(phone("vulkan (Mali-T830)").tier == QualityTier::Low);
    CHECK(phone("vulkan (Mali-G310)").tier == QualityTier::Low);
    CHECK(phone("vulkan (Adreno (TM) 610)").tier == QualityTier::Low);
    CHECK(phone("vulkan (Adreno (TM) 506)").tier == QualityTier::Low);
    CHECK(phone("vulkan (PowerVR Rogue GE8320)").tier == QualityTier::Low);
    // Mid-range.
    CHECK(phone("vulkan (Mali-G76 MC4)").tier == QualityTier::Medium);
    CHECK(phone("vulkan (Mali-G610 MC6)").tier == QualityTier::Medium);
    CHECK(phone("vulkan (Adreno (TM) 642L)").tier == QualityTier::Medium);
    CHECK(phone("vulkan (Adreno (TM) 710)").tier == QualityTier::Medium);
    // Flagship.
    CHECK(phone("vulkan (Mali-G715 Immortalis MC11)").tier == QualityTier::High);
    CHECK(phone("vulkan (Mali-G720)").tier == QualityTier::High);
    // Names as real drivers report them: Arm's proprietary driver and Mesa PanVK, and Arm's 2025
    // 5th-generation names (Dimensity 9500: "Mali-G1-Ultra MC12").
    CHECK(phone("vulkan (Mali-G720-Immortalis MC12, Mali-G720-Immortalis MC12)").tier == QualityTier::High);
    CHECK(phone("vulkan (Immortalis-G925 MC12, panvk)").tier == QualityTier::High);
    CHECK(phone("vulkan (Immortalis-G925 MC12, panvk)").family == GpuFamily::Mali);
    CHECK(phone("vulkan (Mali-G1-Ultra MC12)").tier == QualityTier::High);
    CHECK(phone("vulkan (Mali-G1-Premium)").tier == QualityTier::High);
    CHECK(phone("vulkan (Mali-G1-Pro)").tier == QualityTier::Medium);
    CHECK(phone("vulkan (Adreno (TM) 660)").tier == QualityTier::High);
    CHECK(phone("vulkan (Adreno (TM) 750)").tier == QualityTier::High);
    CHECK(phone("vulkan (Adreno (TM) 830)").tier == QualityTier::High);
    CHECK(phone("vulkan (Samsung Xclipse 940)").tier == QualityTier::High);
    CHECK(phone("metal (Apple A15 GPU)").tier == QualityTier::High);
    // Unknown GPUs keep the project's phone tier.
    CHECK(phone("vulkan (Some Future GPU)").tier == QualityTier::Medium);
    CHECK(phone("vulkan (Some Future GPU)").family == GpuFamily::Unknown);
}

TEST_CASE("device class: RAM and compute only lower the tier") {
    CHECK(phone("vulkan (Adreno (TM) 750)", 2048).tier == QualityTier::Low);
    CHECK(phone("vulkan (Adreno (TM) 750)", 4096).tier == QualityTier::Medium);
    CHECK(phone("vulkan (Adreno (TM) 750)", 0).tier == QualityTier::High); // unknown RAM: no cap
    CHECK(phone("vulkan (Mali-G52 MC2)", 16384).tier == QualityTier::Low); // RAM never raises it
    const DeviceClass capped = phone("vulkan (Adreno (TM) 750)", 2048);
    CHECK(capped.reason.find("2048 MB") != std::string::npos);
    const DeviceClass no_compute = classify_device({"vulkan (Adreno (TM) 750)", true, 8192, false}, QualityTier::Medium);
    CHECK(no_compute.tier == QualityTier::Medium);
}

TEST_CASE("device class: desktop") {
    CHECK(classify_device({"vulkan (llvmpipe (LLVM 21.1.8, 256 bits), llvmpipe)", false, 16384, true}, QualityTier::High).tier ==
          QualityTier::Low);
    CHECK(classify_device({"vulkan (llvmpipe (LLVM 21.1.8, 256 bits), llvmpipe)", false, 16384, true}, QualityTier::High).family ==
          GpuFamily::Software);
    CHECK(classify_device({"direct3d12 (Microsoft Basic Render Driver)", false, 16384, true}, QualityTier::High).tier ==
          QualityTier::Low);
    CHECK(classify_device({"vulkan (Intel(R) UHD Graphics 620)", false, 8192, true}, QualityTier::High).tier ==
          QualityTier::Low); // ADR-1526: Gen 9 integrated graphics are entry level
    CHECK(classify_device({"vulkan (Intel(R) Arc(TM) A770 Graphics)", false, 16384, true}, QualityTier::High).tier ==
          QualityTier::High);
    CHECK(classify_device({"vulkan (NVIDIA GeForce RTX 4070)", false, 32768, true}, QualityTier::Ultra).tier == QualityTier::Ultra);
    CHECK(classify_device({"vulkan (NVIDIA GeForce RTX 4070)", false, 2048, true}, QualityTier::Ultra).tier == QualityTier::Medium);
    const DeviceClass mali = phone("vulkan (Mali-G52 MC2, Mali-G52 MC2)");
    CHECK(mali.reason == "Mali-G52: entry-level GPU");
}

TEST_CASE("residency policy: phones get a RAM-sized asset budget and streaming, desktop is unchanged (ADR-0302)") {
    const auto policy = [](bool mobile, std::uint32_t ram, QualityTier tier = QualityTier::Medium) {
        return residency_policy({"vulkan (Mali-G52 MC2)", mobile, ram, true}, tier);
    };
    CHECK(policy(true, 3072).budget_mb == 512);
    CHECK(policy(true, 4096).budget_mb == 640);
    CHECK(policy(true, 6144).budget_mb == 1024);
    CHECK(policy(true, 8192).budget_mb == 1344);
    CHECK(policy(true, 16384).budget_mb == 1536); // capped
    CHECK(policy(true, 1024).budget_mb == 256);   // floor
    CHECK(policy(true, 0).budget_mb == 512);      // RAM unknown
    CHECK(policy(true, 3072, QualityTier::Low).budget_mb == 384);
    CHECK(policy(true, 1024, QualityTier::Low).budget_mb == 192);
    CHECK(policy(true, 4096).mip_streaming);
    CHECK(policy(true, 4096).reason.find("640 MB") != std::string::npos);
    for (std::uint32_t mb = 512; mb <= 32768; mb += 512) CHECK(policy(true, mb).budget_mb % 64 == 0);
    // Desktop: unlimited, streaming left to the project.
    CHECK(policy(false, 2048).budget_mb == 0);
    CHECK_FALSE(policy(false, 65536).mip_streaming);
}

TEST_CASE("device class: weak desktop GPUs and dual-core CPUs get lower tiers (ADR-1526)") {
    const auto desk = [](const char* gpu, QualityTier fallback = QualityTier::High) {
        return classify_device({gpu, false, 16384, true}, fallback);
    };
    // Intel integrated: HD/UHD and old Iris are entry level, Iris Xe and integrated Arc mid-range.
    CHECK(desk("vulkan (Intel(R) HD Graphics 4000)").tier == QualityTier::Low);
    CHECK(desk("vulkan (Mesa Intel(R) UHD Graphics 630 (CFL GT2), Intel open-source Mesa driver)").tier == QualityTier::Low);
    CHECK(desk("vulkan (Intel(R) Iris(R) Plus Graphics 655)").tier == QualityTier::Low);
    CHECK(desk("vulkan (Mesa Intel(R) Iris(R) Xe Graphics (TGL GT2))").tier == QualityTier::Medium);
    CHECK(desk("vulkan (Intel(R) Arc(TM) Graphics)").tier == QualityTier::Medium);
    CHECK(desk("vulkan (Intel(R) Arc(TM) 140V GPU (16GB))").tier == QualityTier::Medium);
    CHECK(desk("vulkan (Intel(R) Arc(TM) B580 Graphics)").tier == QualityTier::High);
    CHECK(desk("vulkan (Intel(R) Arc(TM) B580 Graphics)").family == GpuFamily::Desktop);
    CHECK(desk("vulkan (Intel(R) Iris(R) Xe Graphics)", QualityTier::Low).tier == QualityTier::Low); // never raised
    // AMD APUs, named by codename (RADV) or model.
    const DeviceClass renoir = desk("vulkan (AMD Radeon Graphics (RADV RENOIR), radv)");
    CHECK(renoir.tier == QualityTier::Low);
    CHECK(renoir.family == GpuFamily::AmdIntegrated);
    CHECK(desk("vulkan (AMD Radeon(TM) Graphics)").tier == QualityTier::Low);
    CHECK(desk("vulkan (AMD Radeon(TM) Vega 8 Graphics)").tier == QualityTier::Low);
    const DeviceClass deck = desk("vulkan (AMD Custom GPU 0405 (RADV VANGOGH), radv)");
    CHECK(deck.tier == QualityTier::Medium);
    CHECK(deck.family == GpuFamily::AmdIntegrated);
    CHECK(desk("vulkan (AMD Radeon 780M Graphics)").tier == QualityTier::Medium);
    CHECK(desk("vulkan (AMD Radeon 680M (RADV REMBRANDT))").tier == QualityTier::Medium);
    CHECK(desk("vulkan (AMD Radeon RX 7800 XT (RADV NAVI32))").tier == QualityTier::High);
    CHECK(desk("vulkan (AMD Radeon RX 7800 XT (RADV NAVI32))").family == GpuFamily::Desktop);
    CHECK(desk("vulkan (AMD Radeon RX 560 Series)").tier == QualityTier::Medium);
    CHECK(desk("vulkan (AMD Radeon R7 200 Series)").tier == QualityTier::Low);
    // NVIDIA entry level.
    CHECK(desk("vulkan (NVIDIA GeForce MX150)").tier == QualityTier::Low);
    CHECK(desk("vulkan (NVIDIA GeForce MX450)").tier == QualityTier::Medium);
    CHECK(desk("vulkan (NVIDIA GeForce GT 1030)").tier == QualityTier::Low);
    CHECK(desk("vulkan (NVIDIA GeForce GT 730)").tier == QualityTier::Low);
    CHECK(desk("vulkan (NVIDIA GeForce GTX 750 Ti)").tier == QualityTier::Medium);
    CHECK(desk("vulkan (NVIDIA GeForce GTX 1650)").tier == QualityTier::Medium);
    CHECK(desk("vulkan (NVIDIA GeForce GTX 1070)").tier == QualityTier::High);
    CHECK(desk("vulkan (NVIDIA GeForce RTX 3060)", QualityTier::Ultra).tier == QualityTier::Ultra);
    const DeviceClass mx = desk("vulkan (NVIDIA GeForce MX150)");
    CHECK(mx.reason == "GeForce MX: entry-level GPU");
    CHECK(desk("vulkan (NVIDIA GeForce RTX 3060)").reason == "discrete GPU: project default");
    // Dual-core desktops are capped at Medium; phones and unknown core counts are not.
    DeviceProfile two{"vulkan (NVIDIA GeForce RTX 3060)", false, 16384, true, 2};
    const DeviceClass capped = classify_device(two, QualityTier::Ultra);
    CHECK(capped.tier == QualityTier::Medium);
    CHECK(capped.reason.find("capped by 2 CPU cores") != std::string::npos);
    two.cpu_cores = 4;
    CHECK(classify_device(two, QualityTier::Ultra).tier == QualityTier::Ultra);
    two.cpu_cores = 0;
    CHECK(classify_device(two, QualityTier::Ultra).tier == QualityTier::Ultra);
    DeviceProfile phone2{"vulkan (Adreno (TM) 750)", true, 8192, true, 2};
    CHECK(classify_device(phone2, QualityTier::Medium).tier == QualityTier::High);
}

TEST_CASE("residency policy: desktop integrated GPUs get a shared-RAM budget and streaming (ADR-1527)") {
    const auto policy = [](const char* gpu, std::uint32_t ram, QualityTier tier = QualityTier::Medium) {
        return residency_policy({gpu, false, ram, true}, tier);
    };
    const char* uhd = "vulkan (Intel(R) UHD Graphics 620)";
    const char* apu = "vulkan (AMD Radeon Graphics (RADV RENOIR))";
    const char* deck = "vulkan (AMD Custom GPU 0405 (RADV VANGOGH))";
    CHECK(policy(uhd, 8192).budget_mb == 2048);
    CHECK(policy(uhd, 4096).budget_mb == 1024);
    CHECK(policy(uhd, 2048).budget_mb == 512);   // floor
    CHECK(policy(uhd, 65536).budget_mb == 3072); // cap
    CHECK(policy(uhd, 0).budget_mb == 1024);     // RAM unknown
    CHECK(policy(uhd, 8192, QualityTier::Low).budget_mb == 1536);
    CHECK(policy(uhd, 8192).mip_streaming);
    CHECK(policy(apu, 16384).budget_mb == 3072);
    CHECK(policy(deck, 16384).mip_streaming);
    CHECK(policy("vulkan (Intel(R) Iris(R) Xe Graphics)", 8192).budget_mb == 2048);
    CHECK(policy(uhd, 8192).reason.find("2048 MB asset budget") != std::string::npos);
    for (std::uint32_t mb = 1024; mb <= 32768; mb += 1000) CHECK(policy(apu, mb).budget_mb % 64 == 0);
    // Discrete and software GPUs keep no budget.
    CHECK(policy("vulkan (NVIDIA GeForce GTX 1650)", 8192).budget_mb == 0);
    CHECK(policy("vulkan (Intel(R) Arc(TM) B580 Graphics)", 8192).budget_mb == 0);
    CHECK(policy("vulkan (llvmpipe (LLVM 15.0.7, 256 bits))", 4096).budget_mb == 0);
    CHECK_FALSE(policy("vulkan (AMD Radeon RX 7800 XT (RADV NAVI32))", 8192).mip_streaming);
}

TEST_CASE("device msaa: integrated desktop GPUs get at most 2x MSAA (ADR-1530)") {
    const auto msaa = [](const char* gpu, bool mobile, std::uint32_t samples) {
        return device_msaa_samples({gpu, mobile, 8192, true}, QualityTier::Low, samples);
    };
    CHECK(msaa("vulkan (Intel(R) UHD Graphics 620)", false, 4) == 2);
    CHECK(msaa("vulkan (Mesa Intel(R) Iris(R) Xe Graphics (TGL GT2))", false, 8) == 2);
    CHECK(msaa("vulkan (AMD Radeon Graphics (RADV RENOIR))", false, 4) == 2);
    CHECK(msaa("vulkan (AMD Custom GPU 0405 (RADV VANGOGH))", false, 4) == 2);
    CHECK(msaa("vulkan (Intel(R) UHD Graphics 620)", false, 2) == 2);
    CHECK(msaa("vulkan (Intel(R) UHD Graphics 620)", false, 1) == 1); // never raised
    // Tile-based phones, discrete and software GPUs keep the preset.
    CHECK(msaa("vulkan (Mali-G52 MC2)", true, 4) == 4);
    CHECK(msaa("vulkan (Adreno (TM) 610)", true, 4) == 4);
    CHECK(msaa("vulkan (NVIDIA GeForce GTX 1650)", false, 4) == 4);
    CHECK(msaa("vulkan (Intel(R) Arc(TM) B580 Graphics)", false, 4) == 4);
    CHECK(msaa("vulkan (llvmpipe (LLVM 15.0.7, 256 bits))", false, 4) == 4);
    CHECK(msaa("vulkan (Apple M1)", false, 4) == 4);
}
