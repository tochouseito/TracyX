#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace tracyx
{
struct CueGraphPass
{
    uint32_t handle = 0;
    std::string_view queue;
    std::string_view name;
};

struct CueGraphResource
{
    uint32_t first = 0;
    uint32_t last = 0;
    std::string_view kind;
    uint32_t slot = 0;
    uint64_t bytes = 0;
    std::string_view name;
};

struct CueGraphUse
{
    uint32_t resource = 0;
    std::string_view access;
    std::string_view state;
};

struct CueGraphBarrier
{
    std::string_view phase;
    uint32_t resource = 0;
    std::string_view kind;
    std::string_view before;
    std::string_view after;
};

struct CueSubmission
{
    uint32_t slot = 0;
    uint64_t dynamicBytes = 0;
    uint64_t sampleFrame = 0;
    uint64_t localUsage = 0;
    uint64_t budget = 0;
};

struct CueGraph
{
    std::map<uint32_t, CueGraphPass> passes;
    std::map<uint32_t, CueGraphResource> resources;
    std::multimap<uint32_t, uint32_t> dependencies;
    std::multimap<uint32_t, CueGraphUse> uses;
    std::multimap<uint32_t, CueGraphBarrier> barriers;
    std::map<uint64_t, CueSubmission> memorySamples;

    /// @brief CueEngine の View ごとの命名規則に従う。共用 Pass は両方へ重複加算しない
    [[nodiscard]] static std::string_view View( std::string_view name, bool dual )
    {
        if( name.starts_with( "EffectPreview." ) ) return "Effect preview";
        if( name.starts_with( "Secondary." ) ) return "Game View";
        if( name.starts_with( "SceneDebug." ) ) return "Scene View";
        if( name == "Scene.Upload" || name == "Scene.Shadows" || name == "Scene.Particles.Compute" ||
            name == "Scene.RayPrepare" )
            return "Shared / other";
        if( name.starts_with( "Scene." ) || name == "MeshPass" || name == "MaterialResolve" ||
            name == "DeferredLighting" ) return dual ? "Scene View" : "Game View";
        return "Shared / other";
    }

    /// @brief 同じ配置 Slot 内の Alias を二重加算せず、一枠分の固定領域の必要量を集計する
    [[nodiscard]] uint64_t FixedBytes() const
    {
        std::map<uint32_t, uint64_t> sizes;
        for( const auto& [index, resource] : resources )
        {
            if( resource.slot != 0 ) sizes[resource.slot] = std::max( sizes[resource.slot], resource.bytes );
        }
        uint64_t bytes = 0;
        for( const auto& [slot, size] : sizes )
        {
            if( size > (std::numeric_limits<uint64_t>::max)() - bytes ) return 0;
            bytes += size;
        }
        return bytes;
    }
};

struct CueGraphSample
{
    // 実行順ごとに IA の頂点・プリミティブ、VS・PS・CS・AS・MS の呼出数、MS 出力数を保持
    // 拡張項目は候補 Instance・提出 Instance・入力 Meshlet・入力三角形・間接描画数の順
    using PipelineCounters = std::array<int64_t, 13>;
    std::optional<CueSubmission> submission;
    std::map<uint32_t, int64_t> durations;
    std::map<uint32_t, PipelineCounters> pipeline;
    std::map<std::pair<uint32_t, uint32_t>, uint64_t> waits;
};

struct CueMemorySample
{
    uint64_t held = 0;
    uint64_t allocated = 0;
    uint64_t released = 0;
    uint64_t upload = 0;
    uint64_t copy = 0;
    uint64_t sampleFrame = 0;
    uint64_t workingSet = 0;
};

struct CueDrawStats
{
    std::string_view mode;
    uint64_t before = 0;
    uint64_t after = 0;
};

struct CueGpuDiagnostic
{
    uint64_t plan = 0;
    uint32_t pass = 0;
    std::string_view kind;
    uint32_t code = 0;
    std::array<uint32_t, 3> thread{};
    std::array<uint32_t, 3> values{};
    uint32_t dropped = 0;
};

struct CueSceneWork
{
    std::string_view culling;
    std::string_view indirect;
    uint64_t prepareUs = 0;
    uint64_t indirectUs = 0;
    uint64_t uploadBytes = 0;
};

struct CueFrameSample
{
    std::map<uint64_t, CueGraphSample> graphs;
    std::map<std::string_view, CueDrawStats> views;
    std::map<std::string_view, uint64_t> triangles;
    std::vector<CueSceneWork> work;
    std::vector<std::pair<std::string_view, double>> passes;
};

/// @brief CueEngine の常駐 Message 文字列を借用する。Worker の読み取り Lock 内のみで構築・参照する
class CueFrameTrace
{
    struct Record
    {
        std::string_view line;

        /// @brief 名前を除く各フィールドを空白で切り出す
        std::string_view Pop()
        {
            auto pos = line.find( ' ' );
            auto result = line.substr( 0, pos );
            line = pos == line.npos ? std::string_view{} : line.substr( pos + 1 );
            return result;
        }

        /// @brief 途中で切れた値や範囲外の値を拒否する
        template<class T>
        bool Number( T& out )
        {
            const auto token = Pop();
            if( token.empty() ) return false;
            const auto result = std::from_chars( token.data(), token.data() + token.size(), out );
            return result.ec == std::errc{} && result.ptr == token.data() + token.size();
        }
    };

public:
    /// @brief Graph の定義と遅れて届く Frame 別の計測を分離し、未選択 Frame の展開を避ける
    void Add( std::string_view message )
    {
        if( message.size() >= 65535 ) return;
        Record record{ message };
        auto type = record.Pop();
        uint64_t id = 0;
        if( type == "CueMem1" )
        {
            CueMemorySample sample;
            if( record.Number( id ) && id && record.Number( sample.held ) && record.Number( sample.allocated ) &&
                record.Number( sample.released ) && record.Number( sample.upload ) && record.Number( sample.copy ) &&
                record.Number( sample.sampleFrame ) && sample.sampleFrame <= id &&
                record.Number( sample.workingSet ) && record.line.empty() )
                m_memory[id] = sample;
            return;
        }
        if( type == "CueFG1" )
        {
            uint64_t plan = 0;
            if( !record.Number( plan ) || !plan ) return;
            auto tag = record.Pop();
            if( tag == "G" )
            {
                CueGpuDiagnostic diagnostic;
                diagnostic.plan = plan;
                if( !record.Number( id ) || !id || !record.Number( diagnostic.pass ) ) return;
                diagnostic.kind = record.Pop();
                if( diagnostic.kind != "Printf" && diagnostic.kind != "Assert" && diagnostic.kind != "Overflow" ) return;
                if( !record.Number( diagnostic.code ) ) return;
                for( auto& n : diagnostic.thread ) if( !record.Number( n ) ) return;
                for( auto& n : diagnostic.values ) if( !record.Number( n ) ) return;
                if( !record.Number( diagnostic.dropped ) || !record.line.empty() ||
                    ( diagnostic.dropped != 0 ) != ( diagnostic.kind == "Overflow" ) ) return;
                m_diagnostics.emplace( id, diagnostic );
                return;
            }
            if( tag != "T" && tag != "F" && tag != "S" && tag != "W" )
            {
                if( m_definitions.emplace( message ).second ) Define( plan, tag, record );
                return;
            }
            if( tag == "F" )
            {
                auto copy = record;
                CueSubmission sample;
                if( copy.Number( id ) && id && ReadSubmission( copy, sample ) && sample.sampleFrame == id )
                    m_graphs[plan].memorySamples[id] = sample;
            }
        }
        else if( type == "GPU" || type == "DrawCandidates" || type == "SceneTriangles" || type == "SceneWork" )
        {
            const auto frame = message.rfind( " frame " );
            if( frame == message.npos ) return;
            record.line = message.substr( frame + 7 );
        }
        else return;
        if( record.Number( id ) && id ) m_frames[id].push_back( message );
    }

    /// @brief 使用可能な結果だけを展開し、旧版 Capture の GPU・描画 Message にも対応する
    [[nodiscard]] CueFrameSample Frame( uint64_t id ) const
    {
        CueFrameSample result;
        const auto found = m_frames.find( id );
        if( found != m_frames.end() )
        {
            for( auto message : found->second ) Parse( message, result );
        }
        return result;
    }

    [[nodiscard]] const CueGraph* Graph( uint64_t plan ) const
    {
        const auto it = m_graphs.find( plan );
        return it == m_graphs.end() ? nullptr : &it->second;
    }

    /// @brief GPU の実行完了順が揃わなくても論理 Frame 順で表示できるようにする
    [[nodiscard]] const auto& Diagnostics() const { return m_diagnostics; }
    [[nodiscard]] const auto& Memory() const { return m_memory; }

private:
    /// @brief 同じ測定結果を参照する後続 Frame と計測時点を区別する
    static bool ReadSubmission( Record r, CueSubmission& sample )
    {
        return r.Number( sample.slot ) && r.Number( sample.dynamicBytes ) && r.Number( sample.sampleFrame ) &&
            r.Number( sample.localUsage ) && r.Number( sample.budget ) && r.line.empty();
    }

    /// @brief 実行順 Index と宣言時 Handle を区別し、Pass 除外や並べ替え後も元の依存を保つ
    void Define( uint64_t plan, std::string_view tag, Record r )
    {
        uint32_t index = 0;
        if( !r.Number( index ) ) return;
        if( tag == "P" )
        {
            CueGraphPass pass;
            if( !r.Number( pass.handle ) ) return;
            pass.queue = r.Pop();
            pass.name = r.line;
            if( !pass.queue.empty() && !pass.name.empty() ) m_graphs[plan].passes[index] = pass;
        }
        else if( tag == "R" )
        {
            CueGraphResource resource;
            if( !r.Number( resource.first ) || !r.Number( resource.last ) || resource.first > resource.last ) return;
            resource.kind = r.Pop();
            if( resource.kind.empty() || !r.Number( resource.slot ) || !r.Number( resource.bytes ) || r.line.empty() ) return;
            resource.name = r.line;
            m_graphs[plan].resources[index] = resource;
        }
        else if( tag == "D" )
        {
            uint32_t dependency = 0;
            if( r.Number( dependency ) && r.line.empty() ) m_graphs[plan].dependencies.emplace( index, dependency );
        }
        else if( tag == "U" )
        {
            CueGraphUse use;
            if( !r.Number( use.resource ) ) return;
            use.access = r.Pop();
            use.state = r.Pop();
            if( !use.access.empty() && !use.state.empty() && r.line.empty() ) m_graphs[plan].uses.emplace( index, use );
        }
        else if( tag == "B" )
        {
            CueGraphBarrier barrier;
            barrier.phase = r.Pop();
            if( barrier.phase.empty() || !r.Number( barrier.resource ) ) return;
            barrier.kind = r.Pop();
            barrier.before = r.Pop();
            barrier.after = r.Pop();
            if( !barrier.kind.empty() && !barrier.before.empty() && !barrier.after.empty() && r.line.empty() )
                m_graphs[plan].barriers.emplace( index, barrier );
        }
    }

    /// @brief Fence 完了通知が遅れても送信時刻や Pass 名では結合せず Frame・Plan・実行順を使う
    static void Parse( std::string_view message, CueFrameSample& result )
    {
        Record r{ message };
        const auto type = r.Pop();
        uint64_t id = 0;
        if( type == "CueFG1" )
        {
            uint64_t plan = 0;
            if( !r.Number( plan ) ) return;
            const auto tag = r.Pop();
            if( !r.Number( id ) ) return;
            if( tag == "F" )
            {
                CueSubmission submit;
                if( ReadSubmission( r, submit ) && submit.sampleFrame <= id )
                    result.graphs[plan].submission = submit;
            }
            else if( tag == "W" )
            {
                uint32_t order = 0;
                uint32_t handle = 0;
                uint64_t fence = 0;
                if( r.Number( order ) && r.Number( handle ) && r.Number( fence ) && fence && r.line.empty() )
                    result.graphs[plan].waits[{ order, handle }] = fence;
            }
            else if( tag == "S" )
            {
                // 0 回と未対応 (-1) を区別する。末尾の拡張項目は旧 Viewer でも読み飛ばせる
                uint32_t index = 0;
                CueGraphSample::PipelineCounters counters{};
                if( !r.Number( index ) ) return;
                counters.fill( -1 );
                for( size_t i = 0; i < counters.size(); ++i )
                {
                    if( ( i == 8 || i == 12 ) && r.line.empty() ) break;
                    if( !r.Number( counters[i] ) || counters[i] < -1 ) return;
                }
                result.graphs[plan].pipeline[index] = counters;
            }
            else if( tag == "T" )
            {
                uint32_t index = 0;
                if( !r.Number( index ) ) return;
                while( !r.line.empty() )
                {
                    int64_t ns = 0;
                    if( !r.Number( ns ) || ns < -1 ) return;
                    if( ns >= 0 ) result.graphs[plan].durations[index] = ns;
                    if( index == (std::numeric_limits<uint32_t>::max)() ) return;
                    ++index;
                }
            }
            return;
        }

        const auto frame = message.rfind( " frame " );
        if( frame == message.npos || frame < type.size() ) return;
        const auto name = frame > type.size() ? message.substr( type.size() + 1, frame - type.size() - 1 ) : std::string_view{};
        r.line = message.substr( frame + 7 );
        if( !r.Number( id ) ) return;
        if( type == "GPU" )
        {
            double ms = 0;
            if( !name.empty() && r.Number( ms ) && std::isfinite( ms ) && ms >= 0 && r.line == "ms" )
                result.passes.emplace_back( name, ms );
        }
        else if( type == "DrawCandidates" && r.Pop() == "mode" )
        {
            CueDrawStats stats;
            // "GPU SECTION" のように空白を含むモード名も保持する
            const auto separator = r.line.find( " -> " );
            if( separator == r.line.npos || !separator ) return;
            const auto split = r.line.rfind( ' ', separator - 1 );
            if( split == r.line.npos ) return;
            stats.mode = r.line.substr( 0, split );
            r.line.remove_prefix( split + 1 );
            if( !name.empty() && !stats.mode.empty() && r.Number( stats.before ) && r.Pop() == "->" &&
                r.Number( stats.after ) && r.line.empty() ) result.views[name] = stats;
        }
        else if( type == "SceneTriangles" )
        {
            uint64_t triangles = 0;
            if( !name.empty() && r.Number( triangles ) && r.line.empty() ) result.triangles[name] = triangles;
        }
        else if( type == "SceneWork" && r.Pop() == "mode" )
        {
            CueSceneWork work;
            const auto split = r.line.find( " indirect " );
            if( split == r.line.npos || !split ) return;
            work.culling = r.line.substr( 0, split );
            r.line.remove_prefix( split + 10 );
            work.indirect = r.Pop();
            if( !work.indirect.empty() && r.Pop() == "prepare_us" && r.Number( work.prepareUs ) &&
                r.Pop() == "indirect_us" && r.Number( work.indirectUs ) && r.Pop() == "upload_bytes" &&
                r.Number( work.uploadBytes ) && r.line.empty() ) result.work.push_back( work );
        }
    }

    std::unordered_set<std::string_view> m_definitions;
    std::multimap<uint64_t, CueGpuDiagnostic> m_diagnostics;
    std::map<uint64_t, CueMemorySample> m_memory;
    std::unordered_map<uint64_t, CueGraph> m_graphs;
    std::unordered_map<uint64_t, std::vector<std::string_view>> m_frames;
};
} // namespace tracyx
