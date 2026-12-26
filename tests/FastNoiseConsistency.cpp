// Every way to evaluate a node (uniform grids, position arrays, tileable, single points) on every feature set must give the same noise.
// Reference: a position array on the lowest feature set. A value may differ by kTolerance of the output range. Beyond that it must match
// the reference kNearStep away from the position: rounding may put a point on the other side of a cell border, but only next to one.
// Usage: FastNoiseConsistency [name filter] [tolerance]. Returns 1 if any row fails
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <numeric>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "FastNoise/FastNoise.h"
#include "FastNoise/Metadata.h"
#include "FastSIMD/FastSIMD_FastNoise_config.h"

#include "../tools/NodeEditor/util/DemoNodeTrees.inl"

using FastNoise::Metadata;
using FastNoise::SmartNode;
using FastSIMD::FeatureSet;
using NodeFn = std::function<SmartNode<>( FeatureSet )>;

#ifdef FASTNOISE_STRICT_FP // Feature sets match exactly
static constexpr bool kStrict = true;
static float kTolerance = 0, kNearStep = 0;
#else
static constexpr bool kStrict = false;
static float kTolerance = 2e-3f;
static float kNearStep = 1.f / 32; // 3e-4 cells at the default feature scale: InvSqrt() estimates differ by up to 4e-4
#endif
static constexpr int kSeed = 1337; // With other seeds or hashes rows of Max Axis, Manhattan and Hybrid can fail by chance: distances tie, and moving by kNearStep doesn't break such a tie

struct Points
{
    int dims;
    int count[4];
    float step[4];
    std::vector<float> pos[4] = {}; // x varies fastest, as in the uniform grid output
    float offset[4] = {};

    Points( int d, std::array<int, 4> counts, std::array<float, 4> steps ) : dims( d )
    {
        for( int a = 0; a < 4; a++ )
        {
            count[a] = counts[a];
            step[a] = steps[a];
            offset[a] = a < d ? -steps[a] * ( counts[a] / 2 ) : 0;
        }
        for( int i = 0; i < Size(); i++ )
        {
            for( int a = 0, div = 1; a < 4; div *= count[a++] )
            {
                pos[a].push_back( offset[a] + step[a] * ( i / div % count[a] ) );
            }
        }
    }

    int Size() const { return count[0] * count[1] * count[2] * count[3]; }
};

static float Single( const SmartNode<>& node, int dims, const float* p )
{
    return dims == 2 ? node->GenSingle2D( p[0], p[1], kSeed ) : dims == 3 ? node->GenSingle3D( p[0], p[1], p[2], kSeed ) : node->GenSingle4D( p[0], p[1], p[2], p[3], kSeed );
}

static FastNoise::OutputMinMax Grid( const SmartNode<>& node, const Points& p, int width, float* out )
{
    const int* c = p.count;
    const float *o = p.offset, *s = p.step;
    return p.dims == 2 ? node->GenUniformGrid2D( out, o[0], o[1], width, c[1], s[0], s[1], kSeed ) :
           p.dims == 3 ? node->GenUniformGrid3D( out, o[0], o[1], o[2], width, c[1], c[2], s[0], s[1], s[2], kSeed ) :
                         node->GenUniformGrid4D( out, o[0], o[1], o[2], o[3], width, c[1], c[2], c[3], s[0], s[1], s[2], s[3], kSeed );
}

static FastNoise::OutputMinMax Array( const SmartNode<>& node, int dims, const std::vector<float>* p, int first, int count, float* out )
{
    const float *x = &p[0][first], *y = &p[1][first], *z = &p[2][first], *w = &p[3][first];
    return dims == 2 ? node->GenPositionArray2D( out, count, x, y, 0, 0, kSeed ) :
           dims == 3 ? node->GenPositionArray3D( out, count, x, y, z, 0, 0, 0, kSeed ) :
                       node->GenPositionArray4D( out, count, x, y, z, w, 0, 0, 0, 0, kSeed );
}

// Power of two steps and offsets: every way to compute the positions gives exactly the same floats
static const Points kPoints[] = { { 2, { 96, 24, 1, 1 }, { 8, 32, 0, 0 } }, { 3, { 64, 8, 5, 1 }, { 8, 32, 64, 0 } }, { 4, { 64, 4, 3, 3 }, { 8, 32, 64, 64 } } };

struct Checker
{
    int rows = 0, failedRows = 0;
    size_t values = 0, flips = 0;

    // index maps out to the points of ref. minMax is the range that the call returned, or nullptr after several calls
    void Row( const std::string& name, const SmartNode<>& refNode, int dims, const std::vector<float>* pos, const std::vector<float>& ref,
              const std::vector<float>& out, const std::vector<int>& index, const FastNoise::OutputMinMax* minMax = nullptr )
    {
        float lo = INFINITY, hi = -INFINITY;
        for( float v : ref )
        {
            if( std::isfinite( v ) )
            {
                lo = std::min( lo, v );
                hi = std::max( hi, v );
            }
        }
        float range = std::max( { hi - lo, std::abs( hi ), std::abs( lo ), 1.f } );
        float tolerance = kTolerance * range, worst = 0;
        int bad = 0, firstBad = 0, near = 0;

        for( size_t i = 0; i < out.size(); i++ )
        {
            int k = index[i];
            float v = out[i], r = ref[k];
            if( std::abs( v - r ) <= tolerance || ( !std::isfinite( v ) && !std::isfinite( r ) ) )
            {
                continue;
            }

            float nearLo = std::isfinite( r ) ? r : INFINITY, nearHi = std::isfinite( r ) ? r : -INFINITY;
            bool nearInvalid = !std::isfinite( r );
            // The positions next to it, repeated to whole vectors: evaluated like the reference, not by another way that is tested here
            std::vector<float> nearPos[4], nearOut( kNearStep == 0 ? 0 : 64 );
            for( int n = 0; n < (int)nearOut.size(); n++ )
            {
                for( int a = 0; a < 4; a++ )
                {
                    nearPos[a].push_back( pos[a][k] + ( a != n / 2 % dims ? 0 : n & 1 ? kNearStep : -kNearStep ) );
                }
            }
            Array( refNode, dims, nearPos, 0, (int)nearOut.size(), nearOut.data() );
            for( float s : nearOut )
            {
                nearInvalid |= !std::isfinite( s );
                nearLo = std::isfinite( s ) ? std::min( nearLo, s ) : nearLo;
                nearHi = std::isfinite( s ) ? std::max( nearHi, s ) : nearHi;
            }
            if( std::isfinite( v ) ? v >= nearLo - tolerance && v <= nearHi + tolerance : nearInvalid )
            {
                near++;
                continue;
            }
            firstBad = bad++ ? firstBad : k;
            worst = std::max( worst, std::isfinite( v - r ) ? std::abs( v - r ) / range : INFINITY );
        }

        bool minMaxOk = !minMax || !std::all_of( out.begin(), out.end(), []( float f ) { return std::isfinite( f ); } ) ||
                        ( minMax->min == *std::min_element( out.begin(), out.end() ) && minMax->max == *std::max_element( out.begin(), out.end() ) );
        rows++;
        values += out.size();
        flips += near;
        if( bad || !minMaxOk )
        {
            failedRows++;
            printf( "FAIL %s: %d of %zu differ, up to %.2g of the range, first at ( %g, %g, %g, %g )%s\n", name.c_str(), bad, out.size(), worst,
                    pos[0][firstBad], pos[1][firstBad], pos[2][firstBad], pos[3][firstBad], minMaxOk ? "" : ", wrong min/max" );
        }
    }

    // Two trees that must give the same noise
    void Same( const std::string& name, const NodeFn& makeRef, const NodeFn& make, const std::vector<FeatureSet>& levels )
    {
        SmartNode<> refNode = makeRef( levels[0] );
        for( const Points& points : kPoints )
        {
            std::vector<int> order( points.Size() );
            std::iota( order.begin(), order.end(), 0 );
            std::vector<float> ref( order.size() ), out( order.size() );
            Array( refNode, points.dims, points.pos, 0, points.Size(), ref.data() );
            for( FeatureSet level : levels )
            {
                Array( make( level ), points.dims, points.pos, 0, points.Size(), out.data() );
                Row( name + " " + std::to_string( points.dims ) + "D " + FastSIMD::GetFeatureSetString( level ), refNode, points.dims, points.pos, ref, out, order );
            }
        }
    }

    void Node( const std::string& name, const NodeFn& make, const std::vector<FeatureSet>& levels )
    {
        SmartNode<> refNode = make( levels[0] );
        if( !refNode )
        {
            printf( "FAIL %s: could not create the node\n", name.c_str() );
            failedRows++;
            return;
        }

        for( const Points& points : kPoints )
        {
            int n = points.Size();
            std::vector<int> order( n ), shuffled;
            std::iota( order.begin(), order.end(), 0 );
            shuffled = order;
            std::shuffle( shuffled.begin(), shuffled.end(), std::mt19937( 1 ) );

            std::vector<float> ref( n ), shuffledPos[4];
            Array( refNode, points.dims, points.pos, 0, n, ref.data() );
            for( int a = 0; a < 4; a++ )
            {
                for( int i : shuffled )
                {
                    shuffledPos[a].push_back( points.pos[a][i] );
                }
            }

            for( FeatureSet level : levels )
            {
                SmartNode<> node = make( level );
                auto row = [&]( const std::string& route, const std::vector<float>& out, const std::vector<int>& index, const FastNoise::OutputMinMax* minMax = nullptr ) {
                    Row( name + " " + std::to_string( points.dims ) + "D " + FastSIMD::GetFeatureSetString( level ) + " " + route, refNode, points.dims, points.pos, ref, out, index, minMax );
                };

                for( int width : { points.count[0], 37, 8, 5, 4 } ) // Whole vectors, any width, and rows shorter than a vector
                {
                    std::vector<int> index;
                    std::copy_if( order.begin(), order.end(), std::back_inserter( index ), [&]( int i ) { return i % points.count[0] < width; } );
                    std::vector<float> out( index.size() );
                    auto minMax = Grid( node, points, width, out.data() );
                    row( "grid width " + std::to_string( width ), out, index, &minMax );
                }

                std::vector<float> out( n );
                auto minMax = Array( node, points.dims, points.pos, 0, n, out.data() );
                row( "position array", out, order, &minMax );
                minMax = Array( node, points.dims, shuffledPos, 0, n, out.data() );
                row( "shuffled array", out, shuffled, &minMax );
                for( int i = 0; i < n; i += 7 )
                {
                    Array( node, points.dims, points.pos, i, std::min( 7, n - i ), &out[i] );
                }
                row( "arrays of 7", out, order );

                std::vector<int> some; // Slow: a whole vector per point
                std::copy_if( order.begin(), order.end(), std::back_inserter( some ), []( int i ) { return i % 5 == 0; } );
                out.clear();
                for( int i : some )
                {
                    float p[4] = { points.pos[0][i], points.pos[1][i], points.pos[2][i], points.pos[3][i] };
                    out.push_back( Single( node, points.dims, p ) );
                }
                row( "single", out, some );
            }
        }
        if( kStrict || refNode->GetMetadata().name != std::string( "White" ) ) // Hashes the position bits, needs GenTileable2D()'s exact sin and cos
        {
            Tileable( name, make, refNode, levels, 61 );
            Tileable( name, make, refNode, levels, 64 ); // Rows of whole vectors
        }
    }

    void Tileable( const std::string& name, const NodeFn& make, const SmartNode<>& refNode, const std::vector<FeatureSet>& levels, int width )
    {
        if( kNearStep == 0 && !kStrict )
        {
            return; // The sin and cos of the reference aren't exactly those of GenTileable2D()
        }
        constexpr int kHeight = 32;
        constexpr double kStep = 8, kTau = 6.283185307179586;
        std::vector<float> pos[4], ref( width * kHeight ), out( ref.size() );
        std::vector<int> order( out.size() );
        std::iota( order.begin(), order.end(), 0 );
        for( int i : order )
        {
            double x = i % width * kTau / width, y = i / width * kTau / kHeight, xr = width * kStep / kTau, yr = kHeight * kStep / kTau;
            float p[4] = { (float)( cos( x ) * xr ), (float)( cos( y ) * yr ), (float)( sin( x ) * xr ), (float)( sin( y ) * yr ) };
            for( int a = 0; a < 4; a++ )
            {
                pos[a].push_back( p[a] );
            }
        }
        if( kStrict )
        {
            refNode->GenTileable2D( ref.data(), width, kHeight, (float)kStep, (float)kStep, kSeed );
        }
        else
        {
            Array( refNode, 4, pos, 0, (int)ref.size(), ref.data() );
        }
        for( FeatureSet level : levels )
        {
            auto minMax = make( level )->GenTileable2D( out.data(), width, kHeight, (float)kStep, (float)kStep, kSeed );
            Row( name + " " + FastSIMD::GetFeatureSetString( level ) + " tileable " + std::to_string( width ), refNode, 4, pos, ref, out, order, &minMax );
        }
    }
};

struct Setting
{
    std::string name;
    std::function<bool( FastNoise::Generator*, FeatureSet )> apply;
};

int main( int argc, char** argv )
{
    std::string filter = argc > 1 ? argv[1] : "";
    kTolerance = argc > 2 ? (float)atof( argv[2] ) : kTolerance;

    std::vector<FeatureSet> levels;
    for( FeatureSet level : FastSIMD::FastSIMD_FastNoise::CompiledFeatureSets::AsArray )
    {
        if( level <= FastSIMD::DetectCpuMaxFeatureSet() )
        {
            levels.push_back( level );
        }
    }
    if( kStrict && levels.back() == FeatureSet::AARCH64 ) // FastSIMD divides with an estimate on NEON, the two can't match exactly
    {
        levels = { FeatureSet::AARCH64 };
    }

    Checker checker;
    auto check = [&]( const std::string& name, const NodeFn& make ) {
        if( name.find( filter ) != std::string::npos )
        {
            checker.Node( name, make, levels );
        }
    };

    NodeFn leaf = []( FeatureSet f ) { return FastNoise::New<FastNoise::Simplex>( f ); };
    NodeFn input = []( FeatureSet f ) { // Away from 0, for inputs that divide
        auto value = FastNoise::New<FastNoise::Value>( f );
        value->SetOutputMin( 0.5f );
        value->SetOutputMax( 0.9f );
        return value;
    };
    NodeFn composite = [leaf]( FeatureSet f ) {
        auto fbm = FastNoise::New<FastNoise::FractalFBm>( f );
        fbm->SetSource( leaf( f ) );
        return fbm;
    };

    for( const Metadata* metadata : Metadata::GetAll() )
    {
        // Sources: a leaf and a composite tree, or every node type an input takes if it doesn't take those (domain warp fractals)
        std::vector<std::pair<std::string, NodeFn>> sources = { { "", leaf } };
        if( metadata->memberNodeLookups.size() )
        {
            sources.push_back( { " of FBm", composite } );
            if( !metadata->memberNodeLookups[0].setFunc( metadata->CreateNode().get(), leaf( FeatureSet::Max ) ) )
            {
                sources.clear();
                for( const Metadata* source : Metadata::GetAll() )
                {
                    if( metadata->memberNodeLookups[0].setFunc( metadata->CreateNode().get(), source->CreateNode() ) )
                    {
                        sources.push_back( { std::string( " of " ) + source->name, [=]( FeatureSet f ) {
                            SmartNode<> node = source->CreateNode( f );
                            source->memberNodeLookups[0].setFunc( node.get(), leaf( f ) );
                            return node;
                        } } );
                    }
                }
            }
        }

        // Settings: every enum value, combined with every other input moved off its default
        std::vector<Setting> enums = { { "", []( FastNoise::Generator*, FeatureSet ) { return true; } } }, others = enums;
        for( const auto& var : metadata->memberVariables )
        {
            std::string name = " " + Metadata::FormatMetadataMemberName( var ) + "=";
            int def = var.valueDefault.i;
            if( var.type == Metadata::MemberVariable::EFloat )
            {
                float value = var.valueDefault.f * 0.5f + 0.75f;
                others.push_back( { name + std::to_string( value ), [=]( FastNoise::Generator* g, FeatureSet ) { return var.setFunc( g, value ); } } );
                continue;
            }
            bool isEnum = var.type == Metadata::MemberVariable::EEnum;
            int end = isEnum ? (int)var.enumNames.size() : var.valueMax.i > def ? std::min( var.valueMax.i, def + 2 ) + 1 : def + 2;
            for( int i = isEnum ? 0 : def + 1; i < end; i++ )
            {
                if( i != def )
                {
                    ( isEnum ? enums : others ).push_back( { name + ( isEnum ? var.enumNames[i] : std::to_string( i ) ), [=]( FastNoise::Generator* g, FeatureSet ) { return var.setFunc( g, i ); } } );
                }
            }
        }
        for( const auto& hybrid : metadata->memberHybrids )
        {
            std::string name = " " + Metadata::FormatMetadataMemberName( hybrid ) + "=";
            float value = hybrid.valueDefault * 0.5f + 0.4f;
            others.push_back( { name + std::to_string( value ), [=]( FastNoise::Generator* g, FeatureSet ) { return hybrid.setValueFunc( g, value ); } } );
            others.push_back( { name + "Value", [=]( FastNoise::Generator* g, FeatureSet f ) { return hybrid.setNodeFunc( g, input( f ) ); } } );
        }

        for( const auto& source : sources )
        {
            for( const Setting& a : enums )
            {
                for( const Setting& b : others )
                {
                    check( metadata->name + source.first + a.name + b.name, [&]( FeatureSet f ) {
                        SmartNode<> node = metadata->CreateNode( f );
                        bool ok = a.apply( node.get(), f ) && b.apply( node.get(), f );
                        for( const auto& lookup : metadata->memberNodeLookups )
                        {
                            ok &= lookup.setFunc( node.get(), source.second( f ) );
                        }
                        return ok ? node : SmartNode<>();
                    } );
                }
            }
        }
    }

    // Without jitter distances are often equal, every way has to pick the same cell. Not for Minkowski, there they are only nearly equal
    float nearStep = std::exchange( kNearStep, 0.f );
    for( auto distance : { FastNoise::DistanceFunction::EuclideanSquared, FastNoise::DistanceFunction::Manhattan, FastNoise::DistanceFunction::Hybrid, FastNoise::DistanceFunction::MaxAxis } )
    {
        check( std::string( "CellularValue Grid Jitter=0 " ) + FastNoise::kDistanceFunction_Strings[(int)distance], [&]( FeatureSet f ) {
            auto cellular = FastNoise::New<FastNoise::CellularValue>( f );
            cellular->SetScale( 128 ); // Exact positions
            cellular->SetGridJitter( 0 );
            cellular->SetValueIndex( 3 );
            cellular->SetDistanceFunction( distance );
            return SmartNode<>( cellular );
        } );
    }
    kNearStep = nearStep;

    // Wider than the position tables that GenTileable2D() has on the stack
    if( std::string( "Simplex" ).find( filter ) != std::string::npos )
    {
        checker.Tileable( "Simplex", leaf, leaf( levels[0] ), levels, 640 );
    }

    for( const auto& tree : gDemoNodeTrees )
    {
        check( tree[0], [&]( FeatureSet f ) { return FastNoise::NewFromEncodedNodeTree( tree[1], f ); } );
    }

    // One cache read by two nodes, one of them at other positions
    check( "Shared GeneratorCache", [&]( FeatureSet f ) {
        auto cache = FastNoise::New<FastNoise::GeneratorCache>( f );
        cache->SetSource( composite( f ) );
        auto divide = FastNoise::New<FastNoise::Divide>( f );
        divide->SetLHS( cache );
        divide->SetRHS( 2.f );
        auto scale = FastNoise::New<FastNoise::DomainScale>( f );
        scale->SetSource( cache );
        scale->SetScaling( 1.5f );
        auto add = FastNoise::New<FastNoise::Add>( f );
        add->SetLHS( divide );
        add->SetRHS( scale );
        auto root = FastNoise::New<FastNoise::Add>( f );
        root->SetLHS( cache );
        root->SetRHS( add );
        return SmartNode<>( root );
    } );

    auto same = [&]( const std::string& name, const NodeFn& makeRef, const NodeFn& make ) {
        if( name.find( filter ) != std::string::npos )
        {
            checker.Same( name, makeRef, make, levels );
        }
    };

    // A cache inside the source of another cache, then read again on its own at the same position
    auto nestedCaches = [&]( bool cached, bool innerFirst ) -> NodeFn {
        return [=]( FeatureSet f ) {
            auto wrap = [&]( SmartNode<> source ) {
                auto cache = FastNoise::New<FastNoise::GeneratorCache>( f );
                cache->SetSource( source );
                return cached ? SmartNode<>( cache ) : source;
            };
            SmartNode<> inner = wrap( input( f ) );
            auto multiply = FastNoise::New<FastNoise::Multiply>( f );
            multiply->SetLHS( inner );
            multiply->SetRHS( 3.f );
            SmartNode<> outer = wrap( multiply );
            auto subtract = FastNoise::New<FastNoise::Subtract>( f );
            subtract->SetLHS( innerFirst ? inner : outer );
            subtract->SetRHS( innerFirst ? outer : inner );
            return SmartNode<>( subtract );
        };
    };
    same( "Nested GeneratorCache, inner first", nestedCaches( false, true ), nestedCaches( true, true ) );
    same( "Nested GeneratorCache, outer first", nestedCaches( false, false ), nestedCaches( true, false ) );

    // A source that changes between two calls at the same position
    for( FeatureSet level : levels )
    {
        auto source = FastNoise::New<FastNoise::Simplex>( level );
        auto cache = FastNoise::New<FastNoise::GeneratorCache>( level );
        cache->SetSource( source );
        cache->GenSingle2D( 12.5f, 33, kSeed );
        source->SetScale( 7 );
        checker.rows++;
        if( cache->GenSingle2D( 12.5f, 33, kSeed ) != source->GenSingle2D( 12.5f, 33, kSeed ) )
        {
            printf( "FAIL %s: GeneratorCache returns the value from before its source changed\n", FastSIMD::GetFeatureSetString( level ) );
            checker.failedRows++;
        }
    }

    // The octaves of a warp fractal are weighted by the length of the warp vector, whatever the amplitude scaling: amplitude 80 and 10 * scaling 8 are the same warp
    for( const Metadata* metadata : Metadata::GetAll() )
    {
        if( metadata->groups.size() && metadata->groups[0] == std::string( "Domain Warp" ) )
        {
            auto warpFractal = [=]( float amplitude, float scaling ) -> NodeFn {
                return [=]( FeatureSet f ) {
                    SmartNode<> node = metadata->CreateNode( f );
                    auto* warp = dynamic_cast<FastNoise::DomainWarp*>( node.get() );
                    warp->SetSource( leaf( f ) );
                    warp->SetWarpAmplitude( amplitude );
                    warp->SetAmplitudeScaling<FastNoise::Dim::X>( scaling );
                    warp->SetAmplitudeScaling<FastNoise::Dim::Y>( scaling );
                    warp->SetAmplitudeScaling<FastNoise::Dim::Z>( scaling );
                    warp->SetAmplitudeScaling<FastNoise::Dim::W>( scaling );
                    auto fractal = FastNoise::New<FastNoise::DomainWarpFractalProgressive>( f );
                    fractal->SetSource( FastNoise::SmartNode<FastNoise::DomainWarp>::DynamicCast( node ) );
                    fractal->SetOctaveCount( 3 );
                    fractal->SetWeightedStrength( 0.5f );
                    return SmartNode<>( fractal );
                };
            };
            if( dynamic_cast<FastNoise::DomainWarp*>( metadata->CreateNode().get() ) )
            {
                same( std::string( metadata->name ) + " amplitude scaling in a weighted fractal", warpFractal( 80, 1 ), warpFractal( 10, 8 ) );
            }
        }
    }

    // Nothing to generate: no output is written, the range is empty and the call returns
    for( FeatureSet level : levels )
    {
        SmartNode<> node = leaf( level );
        std::vector<float> out( 256, 7.f ), pos( 256 );
        const float* p = pos.data();
        float* o = &out[128];
        bool ok = true;

        for( auto c : { std::array<int, 2>{ 0, 4 }, { 4, 0 }, { -2, 4 }, { -2, -20 }, { 0, 0 } } )
        {
            for( FastNoise::OutputMinMax range : { node->GenUniformGrid2D( o, 0, 0, c[0], c[1], 1, 1, kSeed ), node->GenUniformGrid3D( o, 0, 0, 0, c[0], 4, c[1], 1, 1, 1, kSeed ),
                                                   node->GenUniformGrid4D( o, 0, 0, 0, 0, 4, c[0], 4, c[1], 1, 1, 1, 1, kSeed ), node->GenTileable2D( o, c[0], c[1], 1, 1, kSeed ),
                                                   node->GenPositionArray2D( o, std::min( c[0], 0 ), p, p, 0, 0, kSeed ), node->GenPositionArray4D( o, std::min( c[1], 0 ), p, p, p, p, 0, 0, 0, 0, kSeed ) } )
            {
                ok &= range.min > range.max;
            }
        }
        ok &= std::all_of( out.begin(), out.end(), []( float f ) { return f == 7.f; } );
        checker.rows++;
        checker.failedRows += !ok;
        if( !ok )
        {
            printf( "FAIL %s: output or range for empty counts\n", FastSIMD::GetFeatureSetString( level ) );
        }
    }

    // White hashes the bits of its positions, and the size of a grid picks the code that computes them: it has to round the same way
    for( const Points& points : { Points( 2, { 32, 24, 1, 1 }, { 1.7f, 1.7f, 0, 0 } ), Points( 3, { 32, 24, 24, 1 }, { 1.7f, 1.7f, 1.7f, 0 } ), Points( 4, { 32, 24, 24, 24 }, { 1.7f, 1.7f, 1.7f, 1.7f } ) } )
    {
        for( FeatureSet level : levels )
        {
            SmartNode<> node = FastNoise::New<FastNoise::White>( level );
            std::vector<float> full( points.Size() ), part( points.Size() );
            Grid( node, points, 32, full.data() );

            for( int width : { 31, 4 } )
            {
                Grid( node, points, width, part.data() );

                int count = points.Size() / 32 * width, bad = 0;
                for( int i = 0; i < count; i++ )
                {
                    bad += part[i] != full[i / width * 32 + i % width];
                }
                checker.rows++;
                checker.values += count;
                checker.failedRows += bad != 0;
                if( bad )
                {
                    printf( "FAIL White %dD %s: %d of %d values are different in a grid %d wide\n", points.dims, FastSIMD::GetFeatureSetString( level ), bad, count, width );
                }
            }
        }
    }

    printf( "%d rows, %zu values, %zu next to a cell border, %d rows failed\n", checker.rows, checker.values, checker.flips, checker.failedRows );
    return checker.failedRows != 0;
}
