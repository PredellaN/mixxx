#include "waveform/renderers/allshader/waveformrendererstem.h"

#include <QFont>
#include <QImage>
#include <QOpenGLTexture>
#include <cmath>

#include "control/controlproxy.h"
#include "engine/channels/enginedeck.h"
#include "engine/engine.h"
#include "rendergraph/material/rgbamaterial.h"
#include "rendergraph/vertexupdaters/rgbavertexupdater.h"
#include "track/track.h"
#include "util/assert.h"
#include "util/math.h"
#include "waveform/renderers/waveformwidgetrenderer.h"
#include "waveform/waveform.h"
#include "waveform/waveformwidgetfactory.h"

namespace {
#ifdef __SCENEGRAPH__
// FIXME this is a workaround an issue with waveform only drawing partially in
// SG. The workaround is to reduce the the number of vertices, by reducing the
// precision of waveform strips.
const float kPixelPerStrip = 2;
#else
const float kPixelPerStrip = 1;
#endif

// Modulate saturation and value using the same formula as WaveformRendererHSV,
// keeping the stem's base hue fixed.
QColor modulateStemColorByFrequency(
        const QColor& baseColor, float low, float mid, float high) {
    float h = 0.0f;
    float s = 0.0f;
    float v = 0.0f;
    baseColor.getHsvF(&h, &s, &v);

    // Multiply by 1.2 to prevent very dark or washed-out colors (matches WaveformRendererHSV).
    const float total = (low + mid + high) * 1.2f;
    float lo = 0.0f;
    float hi = 0.0f;
    if (total > 0.0f) {
        lo = low / total;
        hi = high / total;
    }

    QColor result;
    result.setHsvF(std::max(0.0f, h),
            std::clamp(1.0f - hi, 0.0f, 1.0f),
            std::clamp(1.0f - lo, 0.0f, 1.0f),
            baseColor.alphaF());
    return result;
}
} // namespace

using namespace rendergraph;

namespace allshader {

WaveformRendererStem::WaveformRendererStem(
        WaveformWidgetRenderer* waveformWidget,
        ::WaveformRendererAbstract::PositionSource type,
        ::WaveformRendererSignalBase::Options options,
        ::WaveformWidgetType::Type waveformType)
        : WaveformRendererSignalBase(waveformWidget, options),
          m_isSlipRenderer(type == ::WaveformRendererAbstract::Slip),
          m_waveformType(waveformType),
          m_splitStemTracks(false),
          m_outlineOpacity(0.15f),
          m_opacity(0.75f) {
    initForRectangles<RGBAMaterial>(0);
    setUsePreprocess(true);
}

void WaveformRendererStem::onSetup(const QDomNode&) {
}

bool WaveformRendererStem::init() {
    m_pStemGain.clear();
    m_pStemMute.clear();

    // Keep a valid drawing order even for displays that provide a static track
    // without a channel group. The stem data itself is independent of the
    // per-stem volume/mute controls, so those controls are optional.
    m_stackOrder.resize(mixxx::kMaxSupportedStems);
    std::iota(m_stackOrder.begin(), m_stackOrder.end(), 0);

    if (m_pWaveformRenderer->getGroup().isEmpty()) {
        return true;
    }
    if (!WaveformRendererSignalBase::init()) {
        return false;
    }
    for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; stemIdx++) {
        QString stemGroup = EngineDeck::getGroupForStem(m_pWaveformRenderer->getGroup(), stemIdx);
        m_pStemGain.emplace_back(
                std::make_unique<ControlProxy>(stemGroup,
                        QStringLiteral("volume")));
        m_pStemMute.emplace_back(
                std::make_unique<ControlProxy>(stemGroup,
                        QStringLiteral("mute")));
        auto bringToForeground = [this, stemIdx](double) {
            if (!m_reorderOnChange) {
                return;
            }
            m_stackOrder.removeAll(stemIdx);
            m_stackOrder.append(stemIdx);
        };
        m_pStemGain.back()->connectValueChanged(this, bringToForeground);
        m_pStemMute.back()->connectValueChanged(this, bringToForeground);
    }

#ifndef __SCENEGRAPH__
    auto* pWaveformWidgetFactory = WaveformWidgetFactory::instance();
    setSplitStemTracks(pWaveformWidgetFactory->isStemSplitTracks());
    connect(pWaveformWidgetFactory,
            &WaveformWidgetFactory::stemSplitTracksChanged,
            this,
            &WaveformRendererStem::setSplitStemTracks);
    setReorderOnChange(pWaveformWidgetFactory->isStemReorderOnChange());
    connect(pWaveformWidgetFactory,
            &WaveformWidgetFactory::stemReorderOnChangeChanged,
            this,
            &WaveformRendererStem::setReorderOnChange);
    setOutlineOpacity(pWaveformWidgetFactory->getStemOutlineOpacity());
    connect(pWaveformWidgetFactory,
            &WaveformWidgetFactory::stemOutlineOpacityChanged,
            this,
            &WaveformRendererStem::setOutlineOpacity);
    setOpacity(pWaveformWidgetFactory->getStemOpacity());
    connect(pWaveformWidgetFactory,
            &WaveformWidgetFactory::stemOpacityChanged,
            this,
            &WaveformRendererStem::setOpacity);
#endif
    return true;
}

void WaveformRendererStem::preprocess() {
    if (!preprocessInner()) {
        if (geometry().vertexCount() != 0) {
            geometry().allocate(0);
            markDirtyGeometry();
        }
    }
}

bool WaveformRendererStem::preprocessInner() {
    TrackPointer pTrack = m_pWaveformRenderer->getTrackInfo();

    if (!pTrack || (m_isSlipRenderer && !m_pWaveformRenderer->isSlipActive())) {
        return false;
    }

    auto stemInfo = pTrack->getStemInfo();
    // If this track isn't a stem track, skip the rendering
    if (stemInfo.isEmpty()) {
        return false;
    }
    auto positionType = m_isSlipRenderer ? ::WaveformRendererAbstract::Slip
                                         : ::WaveformRendererAbstract::Play;

    ConstWaveformPointer waveform = pTrack->getWaveform();
    if (waveform.isNull()) {
        return false;
    }

    const int dataSize = waveform->getDataSize();
    if (dataSize <= 1) {
        return false;
    }

    const WaveformData* data = waveform->data();
    if (data == nullptr) {
        return false;
    }
    // If this waveform doesn't contain stem data, skip the rendering
    if (!waveform->hasStem()) {
        return false;
    }

    uint selectedStems = m_pWaveformRenderer->getSelectedStems();

    const qreal devicePixelRatio = m_pWaveformRenderer->getDevicePixelRatio();
    const int length = static_cast<int>(m_pWaveformRenderer->getLength());
    const int pixelLength = static_cast<int>(m_pWaveformRenderer->getLength() * devicePixelRatio);
    const int stripLength = static_cast<int>(std::ceil(pixelLength / kPixelPerStrip));
    const qreal invDevicePixelRatio = kPixelPerStrip / devicePixelRatio;
    const qreal halfStripSize = kPixelPerStrip / 2.0 / devicePixelRatio;

    // See waveformrenderersimple.cpp for a detailed explanation of the frame and index calculation
    const int visualFramesSize = dataSize / 2;
    const double firstVisualFrame =
            m_pWaveformRenderer->getFirstDisplayedPosition(positionType) * visualFramesSize;
    const double lastVisualFrame =
            m_pWaveformRenderer->getLastDisplayedPosition(positionType) * visualFramesSize;

    // Represents the # of visual frames per horizontal pixel.
    const double visualIncrementPerPixel =
            (lastVisualFrame - firstVisualFrame) / static_cast<double>(pixelLength);
    if (visualIncrementPerPixel == 0.0) {
        return false;
    }
    const double visualIncrementPerStrip = visualIncrementPerPixel * kPixelPerStrip;

    // Per-band gain from the EQ knobs.
    float allGain = 1.0f;
    float lowGain = 1.0f;
    float midGain = 1.0f;
    float highGain = 1.0f;
    getGains(&allGain, &lowGain, &midGain, &highGain);

    const float breadth = static_cast<float>(m_pWaveformRenderer->getBreadth());
    const float stemBreadth = m_splitStemTracks ? breadth / 4.0f : 0;
    const float halfBreadth = (m_splitStemTracks ? stemBreadth : breadth) / 2.0f;

    const float heightFactor = allGain * halfBreadth / m_maxValue;

    // Effective visual frame for x
    double xVisualFrame = qRound(firstVisualFrame / visualIncrementPerPixel) *
            visualIncrementPerPixel;

    const bool isFiltered = m_waveformType == ::WaveformWidgetType::Filtered;
    const bool useLayeredBands = isFiltered && waveform->hasStemFiltered();

    int activeStemCount = 0;
    for (int stemIdx : std::as_const(m_stackOrder)) {
        if (stemIdx < stemInfo.size()) {
            activeStemCount++;
        }
    }

    const int numVerticesPerLine = 6; // 2 triangles
    const int layersPerStem = useLayeredBands ? 6 : 2;
    const int reserved = numVerticesPerLine *
            (activeStemCount * layersPerStem * stripLength + 1);

    geometry().setDrawingMode(Geometry::DrawingMode::Triangles);
    geometry().allocate(reserved);
    markDirtyGeometry();

    RGBAVertexUpdater vertexUpdater{geometry().vertexDataAs<Geometry::RGBAColoredPoint2D>()};
    vertexUpdater.addRectangle({0.f,
                                       halfBreadth - 0.5f},
            {static_cast<float>(length),
                    m_isSlipRenderer ? halfBreadth : halfBreadth + 0.5f},
            {0.f, 0.f, 0.f, 0.f});

    const double maxSamplingRange = visualIncrementPerStrip / 2.0;

    for (int visualIdx = 0; visualIdx < stripLength; visualIdx++) {
        int stemLayer = 0;
        for (int stemIdx : std::as_const(m_stackOrder)) {
            if (stemIdx >= stemInfo.size()) {
                continue;
            }
            const QColor baseStemColor = stemInfo[stemIdx].getColor();
            const int visualFrameStart = std::lround(xVisualFrame - maxSamplingRange);
            const int visualFrameStop = std::lround(xVisualFrame + maxSamplingRange);

            const int visualIndexStart = std::max(visualFrameStart * 2, 0);
            const int visualIndexStop =
                    std::min(std::max(visualFrameStop, visualFrameStart + 1) * 2, dataSize - 1);

            const qreal rVisualIdx = visualIdx * invDevicePixelRatio;

            const int yIndex = m_splitStemTracks ? stemIdx : stemLayer;
            auto emitRect = [&](float value, float r, float g, float b, float a) {
                float height = heightFactor * value;
                if (m_splitStemTracks) {
                    height = std::min(height, halfBreadth);
                }
                vertexUpdater.addRectangle(
                        {static_cast<float>(rVisualIdx - halfStripSize),
                                yIndex * stemBreadth + halfBreadth - height},
                        {static_cast<float>(rVisualIdx + halfStripSize),
                                m_isSlipRenderer
                                        ? yIndex * stemBreadth + halfBreadth
                                        : yIndex * stemBreadth + halfBreadth + height},
                        {r, g, b, a});
            };

            if (useLayeredBands) {
                // Find the max values for each frequency band in the waveform data.
                uchar u8maxLow{};
                uchar u8maxMid{};
                uchar u8maxHigh{};
                for (int chn = 0; chn < 2; chn++) {
                    // data is interleaved left / right
                    for (int i = visualIndexStart + chn; i < visualIndexStop + chn; i += 2) {
                        const WaveformData& waveformData = data[i];
                        u8maxLow = math_max(u8maxLow, waveformData.stemsFiltered[stemIdx].low);
                        u8maxMid = math_max(u8maxMid, waveformData.stemsFiltered[stemIdx].mid);
                        u8maxHigh = math_max(u8maxHigh, waveformData.stemsFiltered[stemIdx].high);
                    }
                }

                float stemVolumeGain = 1.0f;
                if (selectedStems) {
                    stemVolumeGain = !(selectedStems & 1 << stemIdx) ? 0.f : 1.f;
                } else if (!m_pStemMute.empty() && m_pStemMute[stemIdx]->toBool()) {
                    stemVolumeGain = 0.0f;
                } else if (!m_pStemGain.empty()) {
                    stemVolumeGain = static_cast<float>(m_pStemGain[stemIdx]->get());
                }

                const float rawLow = static_cast<float>(u8maxLow);
                const float rawMid = static_cast<float>(u8maxMid);
                const float rawHigh = static_cast<float>(u8maxHigh);
                const float eqLow = rawLow * lowGain;
                const float eqMid = rawMid * midGain;
                const float eqHigh = rawHigh * highGain;

                // Three band layers (low, mid, high) matching WaveformRendererFiltered,
                // using shades centered on the stem's base color.
                const QColor filteredBandColors[3] = {
                        modulateStemColorByFrequency(baseStemColor, 0.6f, 0.4f, 0.0f),
                        baseStemColor,
                        modulateStemColorByFrequency(baseStemColor, 0.0f, 0.4f, 0.6f),
                };
                // Draw background/outline (layerIdx == 0) at full volume & EQ-neutral,
                // then foreground (layerIdx == 1) with stem volume and deck EQ applied.
                for (int layerIdx = 0; layerIdx < 2; ++layerIdx) {
                    const float bands[3] = {
                            layerIdx ? eqLow * stemVolumeGain : rawLow,
                            layerIdx ? eqMid * stemVolumeGain : rawMid,
                            layerIdx ? eqHigh * stemVolumeGain : rawHigh,
                    };
                    const float opacity = layerIdx ? m_opacity : m_outlineOpacity;
                    for (int bandIdx = 0; bandIdx < 3; ++bandIdx) {
                        emitRect(bands[bandIdx],
                                filteredBandColors[bandIdx].redF(),
                                filteredBandColors[bandIdx].greenF(),
                                filteredBandColors[bandIdx].blueF(),
                                filteredBandColors[bandIdx].alphaF() * opacity);
                    }
                }
            } else {
                // Stem is drawn twice with different opacity level, this allow to
                // see the maximum signal by transparency
                uchar u8max{};
                for (int chn = 0; chn < 2; chn++) {
                    // data is interleaved left / right
                    for (int i = visualIndexStart + chn; i < visualIndexStop + chn; i += 2) {
                        const WaveformData& waveformData = data[i];
                        u8max = math_max(u8max, waveformData.stems[stemIdx]);
                    }
                }

                float stemVolumeGain = 1.0f;
                if (selectedStems) {
                    stemVolumeGain = !(selectedStems & 1 << stemIdx) ? 0.f : 1.f;
                } else if (!m_pStemMute.empty() && m_pStemMute[stemIdx]->toBool()) {
                    stemVolumeGain = 0.0f;
                } else if (!m_pStemGain.empty()) {
                    stemVolumeGain = static_cast<float>(m_pStemGain[stemIdx]->get());
                }

                for (int layerIdx = 0; layerIdx < 2; layerIdx++) {
                    float max = static_cast<float>(u8max) * allGain;
                    if (layerIdx) {
                        max *= stemVolumeGain;
                    }
                    emitRect(max,
                            baseStemColor.redF(),
                            baseStemColor.greenF(),
                            baseStemColor.blueF(),
                            baseStemColor.alphaF() * (layerIdx ? m_opacity : m_outlineOpacity));
                }
            }
            stemLayer++;
        }

        xVisualFrame += visualIncrementPerStrip;
    }

    DEBUG_ASSERT(reserved == vertexUpdater.index());

    markDirtyMaterial();

    return true;
}

} // namespace allshader
