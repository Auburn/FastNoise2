#pragma once
#include "Utils.inl"

namespace FastNoise
{
    // sqrt( a ) for a >= 0, one Newton step on the approximate InvSqrt (within a few ulp), 0 for 0 and denormals
    FS_FORCEINLINE static float32v SqrtRefined( float32v a )
    {
        if constexpr( FastSIMD::IsRelaxed() )
        {
            float32v invSqrt = FS::InvSqrt( a );
            float32v s = a * invSqrt;
            s = Fused::FMulAdd( invSqrt * float32v( 0.5f ), Fused::FNMulAdd( s, s, a ), s );

            return FS::Masked( a >= float32v( FLT_MIN ), s ); // InvSqrt of a denormal is infinite before AVX512
        }
        else
        {
            return FS::Sqrt( a );
        }
    }

    // How distances are compared. DistanceFunction is the setting of a node, a metric leaves out work that doesn't change which of two
    // points is closer: the roots of Euclidean and Minkowski are taken once, from the metric of the point that is output
    enum class DistanceMetric
    {
        LengthSquared,
        Manhattan,
        Hybrid, // LengthSquared + Manhattan
        MaxAxis,
        Minkowski, // With its root
        MinkowskiSum, // sum( |d|^P ), P > 0
        MinkowskiSum1_5, // P = 1.5: |d| * sqrt( |d| ) instead of Pow
    };

    static constexpr bool IsMinkowskiSum( DistanceMetric metric )
    {
        return metric == DistanceMetric::MinkowskiSum || metric == DistanceMetric::MinkowskiSum1_5;
    }

    static constexpr bool IsMinkowski( DistanceMetric metric )
    {
        return metric == DistanceMetric::Minkowski || IsMinkowskiSum( metric );
    }

    // Largest MinkowskiSum, the largest float below FLT_MAX. Pow saturates at ~2.4e38, so two large axis terms overflow to +inf and would
    // never beat a search's +inf start distance. The root of the clamped sum is the same float
    static constexpr float kMinkowskiSumMax = 0x1.fffffcp127f;

    // d^P for d >= 0
    FS_FORCEINLINE static float32v MinkowskiPow( DistanceMetric metric, float32v d, float32v minkowskiP )
    {
        return metric == DistanceMetric::MinkowskiSum1_5 ? d * SqrtRefined( d ) : FS::Pow( d, minkowskiP );
    }

    FS_FORCEINLINE static float32v MinkowskiRoot( float32v sum, float32v minkowskiP )
    {
        return FS::Pow( sum, FS::Reciprocal( minkowskiP ) );
    }

    // d: distance on each axis
    template<DistanceMetric METRIC, size_t D>
    FS_FORCEINLINE static float32v CalcMetric( float32v minkowskiP, const float32v ( &d )[D] )
    {
        if constexpr( METRIC == DistanceMetric::MaxAxis && D > 1 && ( float32v::FeatureFlags & FastSIMD::FeatureFlag::AVX512_DQ ) )
        {
            // vrangeps 0xB: the larger magnitude with the sign cleared = max( |a|, |b| ) in one instruction
            auto maxAbs = []( auto a, auto b ) { return _mm512_range_ps( a, b, 0xB ); };
            float32v max = d[0];
            for( size_t i = 1; i < D; i++ )
            {
                max = FS::NativeExec<float32v>( maxAbs, max, d[i] );
            }
            return max;
        }

        float32v sum;
        for( size_t i = 0; i < D; i++ )
        {
            float32v term = FS::Abs( d[i] );
            if constexpr( METRIC == DistanceMetric::LengthSquared ) term = d[i] * d[i];
            if constexpr( METRIC == DistanceMetric::Hybrid ) term = Fused::FMulAdd( d[i], d[i], term );
            if constexpr( IsMinkowski( METRIC ) ) term = MinkowskiPow( METRIC, term, minkowskiP );

            if( i == 0 ) sum = term;
            else sum = METRIC == DistanceMetric::MaxAxis ? FS::Max( sum, term ) : sum + term;
        }

        if constexpr( METRIC == DistanceMetric::Minkowski ) return MinkowskiRoot( sum, minkowskiP );
        if constexpr( IsMinkowskiSum( METRIC ) ) return FS::Min( sum, float32v( kMinkowskiSumMax ) );
        return sum;
    }

    template<typename... P>
    FS_FORCEINLINE static float32v CalcDistance( DistanceFunction distFunc, float32v minkowskiP, P... pos )
    {
        switch( distFunc )
        {
            default:
            case DistanceFunction::Euclidean: return FastLengthSqrt( CalcMetric<DistanceMetric::LengthSquared>( minkowskiP, { pos... } ) );
            case DistanceFunction::EuclideanSquared: return CalcMetric<DistanceMetric::LengthSquared>( minkowskiP, { pos... } );
            case DistanceFunction::Manhattan: return CalcMetric<DistanceMetric::Manhattan>( minkowskiP, { pos... } );
            case DistanceFunction::Hybrid: return CalcMetric<DistanceMetric::Hybrid>( minkowskiP, { pos... } );
            case DistanceFunction::MaxAxis: return CalcMetric<DistanceMetric::MaxAxis>( minkowskiP, { pos... } );
            case DistanceFunction::Minkowski: return CalcMetric<DistanceMetric::Minkowski>( minkowskiP, { pos... } );
        }
    }
}
