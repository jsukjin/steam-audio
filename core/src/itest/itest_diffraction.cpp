//
// Copyright 2017-2023 Valve Corporation.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

//
// Diffraction test map.
//
// Loads data/meshes/diffraction.obj and runs the pathing / diffraction pipeline
// (probe-based paths, UTD deviation, diffraction EQ) between a draggable source
// and listener. The preset buttons jump to configurations that exercise specific
// diffraction cases (door edge, narrow slit, pillar shadow, low ledge).
//

#include <ambisonics_binaural_effect.h>
#include <ambisonics_rotate_effect.h>
#include <probe_batch.h>
#include <probe_generator.h>
#include <path_simulator.h>
#include <path_effect.h>
#include <profiler.h>
#include <sh.h>
#include "helpers.h"
#include "ui_window.h"
using namespace ipl;

#include <phonon.h>

#include "itest.h"

namespace
{
    struct DiffractionPreset
    {
        const char* name;
        Vector3f source;
        Vector3f listener;
    };

    // Coordinates match the layout in data/meshes/diffraction.obj.
    const DiffractionPreset kPresets[] =
    {
        { "Wall A edge (2m door)", Vector3f(-6.0f, 1.5f, -6.0f), Vector3f(-6.0f, 1.5f,  0.0f) },
        { "Wall B slit (0.4m)",    Vector3f(-3.0f, 1.5f,  0.0f), Vector3f( 2.0f, 1.5f,  6.0f) },
        { "Pillar shadow",         Vector3f( 7.0f, 1.5f, -6.0f), Vector3f( 2.0f, 1.5f, -6.0f) },
        { "Over low ledge",        Vector3f(-5.0f, 1.5f,  4.5f), Vector3f(-5.0f, 1.5f,  8.0f) },
    };
}

ITEST(diffraction)
{
    auto context = make_shared<Context>(nullptr, nullptr, nullptr, SIMDLevel::AVX2, STEAMAUDIO_VERSION);

    auto scene = loadMesh(context, "diffraction.obj", "diffraction.mtl", SceneType::Default);
    auto& mesh = std::static_pointer_cast<StaticMesh>(std::static_pointer_cast<Scene>(scene)->staticMeshes().front())->mesh();

    AudioSettings audioSettings{};
    audioSettings.samplingRate = 44100;
    audioSettings.frameSize = 1024;

    HRTFSettings hrtfSettings{};
    HRTFDatabase hrtf(hrtfSettings, audioSettings.samplingRate, audioSettings.frameSize);

    // Room spans roughly [-10, 10] in x and z; probes are generated over the floor.
    Matrix4x4f localToWorldTransform{};
    localToWorldTransform.identity();
    localToWorldTransform *= 20;

    const auto spacing = 1.0f;
    const auto height = 1.5f;
    ProbeArray probes;
    ProbeGenerator::generateProbes(*scene, localToWorldTransform, ProbeGenerationType::UniformFloor, spacing, height, probes);
    printf("%d probes.\n", probes.numProbes());

    auto probeBatch = make_shared<ProbeBatch>();
    probeBatch->addProbeArray(probes);
    probeBatch->commit();

    ProbeManager probeManager;
    probeManager.addProbeBatch(probeBatch);
    probeManager.commit();

    const auto kOrder = 3;
    const auto kNumCoeffs = SphericalHarmonics::numCoeffsForOrder(kOrder);
    const auto kNumVisSamples = 1;
    const auto kProbeVisRadius = 0.0f;
    const auto kProbeVisThreshold = 0.5f;
    const auto kProbeVisRange = INFINITY;
    const auto kProbeVisRangeRealTime = 2.0f * spacing;
    const auto kProbePathRange = INFINITY;
    const auto kNumThreads = 8;
    const auto kSpatializeInPathEffect = true;

    BakedDataIdentifier identifier;
    identifier.variation = BakedDataVariation::Dynamic;
    identifier.type = BakedDataType::Pathing;

    auto pathProgressCallback = [](const float percentComplete, void*)
    {
        printf("\rGenerating path data (%3d%%)", static_cast<int>(100.0f * percentComplete));
    };

    PathBaker::bake(*scene, identifier, kNumVisSamples, kProbeVisRadius, kProbeVisThreshold, kProbeVisRange,
                    kProbeVisRangeRealTime, kProbePathRange, true, -Vector3f::kYAxis, true, kNumThreads, *probeBatch, pathProgressCallback);
    printf("\n");

    PathSimulator pathSimulator(*probeBatch, kNumVisSamples, true, -Vector3f::kYAxis);

    auto speakerLayout = SpeakerLayout{SpeakerLayoutType::Stereo};

    PathEffectSettings pathSettings{};
    pathSettings.maxOrder = kOrder;
    pathSettings.spatialize = kSpatializeInPathEffect;
    pathSettings.speakerLayout = &speakerLayout;
    pathSettings.hrtf = &hrtf;

    PathEffect pathEffect(audioSettings, pathSettings);

    // Double-buffered EQ/SH coefficients: simulation writes [1], audio reads [0].
    Array<float> readEQGains(Bands::kNumBands);
    Array<float> readCoeffs(kNumCoeffs);
    Array<float> writeEQGains(Bands::kNumBands);
    Array<float> writeCoeffs(kNumCoeffs);
    Array<float>* eqGains[2] = { &readEQGains, &writeEQGains };
    Array<float>* coeffs[2] = { &readCoeffs, &writeCoeffs };
    memset(readEQGains.flatData(), 0, Bands::kNumBands * sizeof(float));
    memset(readCoeffs.flatData(), 0, kNumCoeffs * sizeof(float));
    memset(writeEQGains.flatData(), 0, Bands::kNumBands * sizeof(float));
    memset(writeCoeffs.flatData(), 0, kNumCoeffs * sizeof(float));
    for (auto i = 0; i < Bands::kNumBands; ++i)
    {
        readEQGains[i] = 1.0f;
    }

    Vector3f avgDirection(0.0f, 0.0f, 0.0f);
    float distanceRatio = 1.0f;
    float pathingDeviation = 0.0f;
    std::mutex mutex;
    std::atomic<bool> newDataWritten = false;

    Vector3f sourcePosition = kPresets[0].source;
    Vector3f listenerPosition = kPresets[0].listener;
    int dragTarget = 0; // 0 = none, 1 = source, 2 = listener
    auto showMesh = true;
    auto showProbes = false;
    auto showRays = true;
    auto normalizeEQ = false;
    auto enableValidation = false;
    auto findAlternatePaths = false;
    auto simplifyPaths = false;
    Vector3f screenPoint(0.0f, 0.0f, 0.0f);

    struct VisState
    {
        std::vector<Vector3f> from;
        std::vector<Vector3f> to;
        std::vector<UIColor> color;
    } visState;

    auto visualizeValidationRay = [](Vector3f from, Vector3f to, bool occluded, void* userData)
    {
        auto* state = reinterpret_cast<VisState*>(userData);
        state->from.push_back(from);
        state->to.push_back(to);
        state->color.push_back(occluded ? UIColor::kRed : UIColor::kCyan);
    };

    auto gui = [&]()
    {
        ImGui::Text("Presets");
        for (auto i = 0; i < IM_ARRAYSIZE(kPresets); ++i)
        {
            if (ImGui::Button(kPresets[i].name))
            {
                sourcePosition = kPresets[i].source;
                listenerPosition = kPresets[i].listener;
                newDataWritten = false;
            }
        }

        ImGui::Separator();
        if (ImGui::Button("Drop Source (camera)"))
        {
            sourcePosition = UIWindow::sCamera.origin;
            newDataWritten = false;
        }
        ImGui::SameLine();
        if (ImGui::Button("Drop Listener (camera)"))
        {
            listenerPosition = UIWindow::sCamera.origin;
            newDataWritten = false;
        }
        ImGui::RadioButton("Drag none", &dragTarget, 0);
        ImGui::SameLine();
        ImGui::RadioButton("Drag source", &dragTarget, 1);
        ImGui::SameLine();
        ImGui::RadioButton("Drag listener", &dragTarget, 2);

        ImGui::Separator();
        ImGui::Checkbox("Show mesh", &showMesh);
        ImGui::Checkbox("Show probes", &showProbes);
        ImGui::Checkbox("Show validation rays", &showRays);
        ImGui::Checkbox("Enable validation", &enableValidation);
        ImGui::Checkbox("Find alternate paths", &findAlternatePaths);
        ImGui::Checkbox("Simplify paths", &simplifyPaths);
        ImGui::Checkbox("Normalize EQ", &normalizeEQ);

        ImGui::Separator();
        ImGui::Text("Distance ratio: %.4f", distanceRatio);
        ImGui::Text("Total deviation (rad): %.4f", pathingDeviation);
        ImGui::Text("Source   (%.2f, %.2f, %.2f)", sourcePosition.x(), sourcePosition.y(), sourcePosition.z());
        ImGui::Text("Listener (%.2f, %.2f, %.2f)", listenerPosition.x(), listenerPosition.y(), listenerPosition.z());
    };

    const auto kNumTimes = 10;
    double times[kNumTimes] = { 0.0 };
    auto curTime = 0;
    auto avgTime = 0.0;
    auto minTime = std::numeric_limits<double>::infinity();
    auto maxTime = 0.0;

    auto display = [&]()
    {
        if (showMesh)
        {
            UIWindow::drawMesh(mesh);
        }

        if (showProbes)
        {
            for (auto i = 0; i < probes.numProbes(); ++i)
            {
                UIWindow::drawPoint(probes[i].influence.center, UIColor::kBlue, 6.0f);
            }
        }

        UIWindow::drawPoint(sourcePosition, UIColor::kRed, 10.0f);
        UIWindow::drawPoint(listenerPosition, UIColor::kGreen, 10.0f);

        if (showRays)
        {
            for (auto i = 0; i < visState.from.size(); ++i)
            {
                UIWindow::drawLineSegment(visState.from[i], visState.to[i], visState.color[i], 2.0f);
            }
        }

        if (dragTarget != 0 && UIWindow::dragMode())
        {
            screenPoint = UIWindow::screenToWorld(scene, height);
            UIWindow::drawPoint(screenPoint, UIColor::kYellow, 5.0f);
            if (dragTarget == 1)
            {
                sourcePosition = screenPoint;
            }
            else
            {
                listenerPosition = screenPoint;
            }
            newDataWritten = false;
        }

        std::lock_guard<std::mutex> lock(mutex);

        if (!newDataWritten)
        {
            Timer timer;
            timer.start();

            ProbeNeighborhood sourceProbes;
            probeManager.getInfluencingProbes(sourcePosition, sourceProbes);
            sourceProbes.checkOcclusion(*scene, sourcePosition);
            sourceProbes.calcWeights(sourcePosition);

            ProbeNeighborhood listenerProbes;
            probeManager.getInfluencingProbes(listenerPosition, listenerProbes);
            listenerProbes.checkOcclusion(*scene, listenerPosition);
            listenerProbes.calcWeights(listenerPosition);

            visState.from.clear();
            visState.to.clear();
            visState.color.clear();

            pathSimulator.findPaths(sourcePosition, listenerPosition, *scene, *probeBatch, sourceProbes, listenerProbes,
                                    kProbeVisRadius, kProbeVisThreshold, kProbeVisRangeRealTime, kOrder,
                                    enableValidation, findAlternatePaths, simplifyPaths, true,
                                    eqGains[1]->data(), coeffs[1]->data(), DistanceAttenuationModel{}, DeviationModel{},
                                    &avgDirection, &distanceRatio, &pathingDeviation,
                                    showRays ? visualizeValidationRay : (ValidationRayVisualizationCallback) nullptr, &visState);

            newDataWritten = true;

            auto usElapsed = timer.elapsedMicroseconds();
            minTime = std::min(minTime, usElapsed);
            maxTime = std::max(maxTime, usElapsed);
            avgTime = (avgTime * kNumTimes - times[curTime] + usElapsed) / kNumTimes;
            times[curTime] = usElapsed;
            curTime = (curTime + 1) % kNumTimes;
            printf("\rPath time (us): avg %5.2f min %5.2f max %5.2f", avgTime, minTime, maxTime);
        }

        Ray ray{ listenerPosition, avgDirection };
        UIWindow::drawRay(ray, UIColor::kMagenta, 2.0f);
    };

    AudioBuffer mono(1, audioSettings.frameSize);
    AudioBuffer ambisonics(SphericalHarmonics::numCoeffsForOrder(kOrder), audioSettings.frameSize);

    AmbisonicsRotateEffectSettings rotateSettings{};
    rotateSettings.maxOrder = kOrder;
    AmbisonicsRotateEffect rotateEffect(audioSettings, rotateSettings);

    AmbisonicsBinauralEffectSettings binauralSettings{};
    binauralSettings.maxOrder = kOrder;
    binauralSettings.hrtf = &hrtf;
    AmbisonicsBinauralEffect binauralEffect(audioSettings, binauralSettings);

    auto processAudio = [&](const AudioBuffer& inBuffer, AudioBuffer& outBuffer)
    {
        outBuffer.makeSilent();

        if (newDataWritten)
        {
            std::swap(eqGains[0], eqGains[1]);
            std::swap(coeffs[0], coeffs[1]);
            newDataWritten = false;
        }

        AudioBuffer::downmix(inBuffer, mono);

        PathEffectParams pathParams{};
        pathParams.eqCoeffs = eqGains[0]->data();
        pathParams.shCoeffs = coeffs[0]->data();
        pathParams.order = pathSettings.maxOrder;
        pathParams.normalizeEQ = normalizeEQ;

        float* shCoeffs = coeffs[0]->data();
        float distanceScale = pathParams.shCoeffs[0] > 0.0f ? 1.0f / (2.0f * sqrtf(Math::kPi) * pathParams.shCoeffs[0]) : 1.0f;
        for (int i = 0; i < coeffs[0]->totalSize(); ++i)
        {
            shCoeffs[i] *= distanceScale;
        }

        if (kSpatializeInPathEffect)
        {
            pathParams.binaural = true;
            pathParams.hrtf = &hrtf;
            pathParams.listener = &UIWindow::sCamera;
            pathEffect.apply(pathParams, mono, outBuffer);
        }
        else
        {
            pathEffect.apply(pathParams, mono, ambisonics);

            AmbisonicsRotateEffectParams rotateParams{};
            rotateParams.orientation = &UIWindow::sCamera;
            rotateParams.order = kOrder;
            rotateEffect.apply(rotateParams, ambisonics, ambisonics);

            AmbisonicsBinauralEffectParams binauralParams{};
            binauralParams.hrtf = &hrtf;
            binauralParams.order = kOrder;
            binauralEffect.apply(binauralParams, ambisonics, outBuffer);
        }
    };

    auto processTail = [&](AudioBuffer& out)
    {
        if (kSpatializeInPathEffect)
        {
            return pathEffect.tail(out);
        }
        out.makeSilent();
        return AudioEffectState::TailComplete;
    };

    UIWindow window;
    window.run(gui, display, processAudio, processTail);
}
