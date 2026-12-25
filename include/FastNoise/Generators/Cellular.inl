#include <tuple>

#include "Cellular.h"
#include "CellularFloor.inl"
#include "CellularPruned.inl"

namespace FastNoise
{
    // The settings that a search kernel is compiled for: one of METRICS, up to COUNT closest points, size jitter only if SIZE_JITTER
    template<int COUNT, bool SIZE_JITTER, DistanceMetric... METRICS>
    struct CellVariant
    {
        static constexpr int kCount = COUNT;
        static constexpr bool kSizeJitter = SIZE_JITTER;
        static constexpr bool kMinkowski = ( IsMinkowski( METRICS ) || ... );

        // Only for exactly these settings. Kernels for several metrics read all three settings from the node
        static constexpr bool kFixed = sizeof...( METRICS ) == 1;
        static constexpr DistanceMetric kMetric = std::get<0>( std::make_tuple( METRICS... ) );

        static constexpr bool Is( DistanceMetric metric )
        {
            return kFixed && metric == kMetric;
        }

        static constexpr bool Matches( DistanceMetric metric, int count, bool sizeJitter )
        {
            return ( ( metric == METRICS ) || ... ) && count <= COUNT && ( SIZE_JITTER || !sizeJitter );
        }

        // metric: one of METRICS
        template<size_t D>
        FS_FORCEINLINE static float32v Distance( DistanceMetric metric, float32v minkowskiP, const float32v ( &d )[D] )
        {
            float32v distance;
            (void)( ( metric == METRICS && ( distance = CalcMetric<METRICS>( minkowskiP, d ), true ) ) || ... );
            return distance;
        }
    };

    template<typename... V>
    struct CellVariantList {};

    // A node runs the first variant that matches its settings: common settings have their own, the last two are for all others
    // Without its own variants Manhattan with 2 to 4 points measured 10-40% slower
    template<int MAX_COUNT>
    using CellVariants = CellVariantList<
        CellVariant<1, false, DistanceMetric::LengthSquared>,
        CellVariant<2, false, DistanceMetric::LengthSquared>,
        CellVariant<3, false, DistanceMetric::LengthSquared>,
        CellVariant<4, false, DistanceMetric::LengthSquared>,
        CellVariant<1, true, DistanceMetric::LengthSquared>,
        CellVariant<1, false, DistanceMetric::Manhattan>,
        CellVariant<2, false, DistanceMetric::Manhattan>,
        CellVariant<3, false, DistanceMetric::Manhattan>,
        CellVariant<4, false, DistanceMetric::Manhattan>,
        CellVariant<1, false, DistanceMetric::Hybrid>,
        CellVariant<1, false, DistanceMetric::MaxAxis>,
        CellVariant<1, false, DistanceMetric::MinkowskiSum1_5>,
        CellVariant<MAX_COUNT, true, DistanceMetric::MinkowskiSum1_5, DistanceMetric::MinkowskiSum, DistanceMetric::Minkowski>,
        CellVariant<MAX_COUNT, true, DistanceMetric::LengthSquared, DistanceMetric::Manhattan, DistanceMetric::Hybrid, DistanceMetric::MaxAxis>>;
}

// The final node classes implement:
// kMaxCount: the most points that the node ever needs
// Nearest<COUNT, D>: what its search keeps
// LastIndex(): the index of the furthest point that it needs with its settings
// Output( in, nearest ): its value
template<FastSIMD::FeatureSet SIMD, typename PARENT>
class FastSIMD::DispatchClass<Cellular<PARENT>, SIMD> : public virtual Cellular<PARENT>, public DispatchClass<PARENT, SIMD>
{
    using GenResult = typename DispatchClass<Generator, SIMD>::GenResult;

    template<typename... P>
    using Kernel = GenResult( FS_VECTORCALL* )( const DispatchClass*, int32v, P... );

public:
    template<typename... P>
    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, P... pos ) const
    {
        return std::get<Kernel<P...>>( mKernels )( this, seed, pos... );
    }

protected:
    // Called by the constructor of the final class, sets its kernels along with its Gen functions
    template<typename NODE>
    void SetGenFns()
    {
        DispatchClass<Generator, SIMD>::template SetGenFns<NODE>();
        SelectKernels<NODE>();
    }

    // Every setter calls this, through OnSettingChanged() of the final class
    template<typename NODE>
    void SelectKernels()
    {
        mSizeJitterActive = this->mSizeJitter.simdGeneratorPtr || this->mSizeJitter.constant != 0.0f;
        mMetric = SelectMetric();
        mSquareRoot = mMetric == DistanceMetric::LengthSquared && this->mDistanceFunction != DistanceFunction::EuclideanSquared;

        int count = static_cast<const NODE*>( this )->LastIndex() + 1;
        mFloorCellsAlwaysSuffice2D = IsJitterWithinFloorLimit<2>( count );
        mFloorCellsAlwaysSuffice3D = IsJitterWithinFloorLimit<3>( count );

        CellVariants<NODE::kMaxCount> variants;
        SelectKernel<NODE, float32v, float32v>( count, variants );
        SelectKernel<NODE, float32v, float32v, float32v>( count, variants );
        SelectKernel<NODE, float32v, float32v, float32v, float32v>( count, variants );
    }

    // Everything that only depends on settings, set by SelectKernels()
    DistanceMetric mMetric; // Euclidean and Minkowski also run others than their own, see SelectMetric()
    bool mSquareRoot; // The distance is the square root of the metric
    bool mSizeJitterActive;
    bool mFloorCellsAlwaysSuffice2D, mFloorCellsAlwaysSuffice3D;

private:
    std::tuple<Kernel<float32v, float32v>, Kernel<float32v, float32v, float32v>, Kernel<float32v, float32v, float32v, float32v>> mKernels;

    template<typename NODE, typename... P, typename... V>
    void SelectKernel( int count, CellVariantList<V...> )
    {
        ( SelectIfMatching<V, NODE, P...>( count ) || ... );
    }

    template<typename V, typename NODE, typename... P>
    bool SelectIfMatching( int count )
    {
        if constexpr( V::kCount <= NODE::kMaxCount )
        {
            if( V::Matches( mMetric, count, mSizeJitterActive ) )
            {
                std::get<Kernel<P...>>( mKernels ) = &SearchKernel<V, NODE, P...>;
                return true;
            }
        }
        return false;
    }

    template<int D>
    bool IsJitterWithinFloorLimit( int count ) const
    {
        // Not without jitter, see ShouldSearchFloorFirst()
        if( count > 1 || mSizeJitterActive || this->mGridJitter.simdGeneratorPtr || this->mGridJitter.constant == 0.0f )
        {
            return false;
        }
        constexpr float kSlack = 1 - 1.f / 1024; // For approximate InvSqrt
        return std::abs( this->mGridJitter.constant * kCellJitter<D> ) <= FloorCellsJitterLimit( mMetric, D ) * kSlack;
    }

    DistanceMetric SelectMetric() const
    {
        switch( this->mDistanceFunction )
        {
        default:
        case DistanceFunction::Euclidean:
        case DistanceFunction::EuclideanSquared:
            return DistanceMetric::LengthSquared;
        case DistanceFunction::Manhattan:
            return DistanceMetric::Manhattan;
        case DistanceFunction::Hybrid:
            return DistanceMetric::Hybrid;
        case DistanceFunction::MaxAxis:
            return DistanceMetric::MaxAxis;
        case DistanceFunction::Minkowski:
            if( mSizeJitterActive ) // Multiplies the distance, not the sum
            {
                return DistanceMetric::Minkowski;
            }
            if( !this->mMinkowskiP.simdGeneratorPtr )
            {
                float p = this->mMinkowskiP.constant;
                if( p == 1.0f ) return DistanceMetric::Manhattan;
                if( p == 2.0f ) return DistanceMetric::LengthSquared;
                if( p == 1.5f ) return DistanceMetric::MinkowskiSum1_5;
            }
            return DistanceMetric::MinkowskiSum;
        }
    }

    // Reads members from the final node class, there they are at static offsets
    template<typename V, typename NODE, typename... P>
    static GenResult FS_VECTORCALL SearchKernel( const DispatchClass* node, int32v seed, P... pos )
    {
        constexpr int D = sizeof...( P );
        const NODE* self = static_cast<const NODE*>( node );

        CellQuery<V, D> in;
        in.metric = self->mMetric;
        in.sizeJitterActive = self->mSizeJitterActive;
        in.last = self->LastIndex();
        in.floorCellsAlwaysSuffice = ( D == 2 && self->mFloorCellsAlwaysSuffice2D ) || ( D == 3 && self->mFloorCellsAlwaysSuffice3D );
        in.sourceSeed = seed;
        in.seed = seed + int32v( self->mSeedOffset );
        in.jitter = float32v( kCellJitter<D> ) * self->GetSourceValue( self->mGridJitter, seed, pos... );
        in.minSizeFactor = float32v( 1 );
        if( in.HasSizeJitter() )
        {
            float32v sizeJitter = self->GetSourceValue( self->mSizeJitter, seed, pos... );
            in.sizeJitter = sizeJitter * float32v( 1.f / kCellSizeJitterMax<D> );
            in.minSizeFactor = FS::Min( sizeJitter + float32v( 1 ), float32v( 1 ) );
        }
        in.minkowskiP = float32v( 0 );
        if constexpr( V::kMinkowski )
        {
            in.minkowskiP = self->GetSourceValue( self->mMinkowskiP, seed, pos... );
            if( in.Metric() == DistanceMetric::MinkowskiSum && !IsMinkowskiPAccurate( in.minkowskiP ) )
            {
                in.metric = DistanceMetric::Minkowski;
            }
        }

        self->ScalePositions( self, pos... );
        const float32v scaledPos[] = { pos... };
        in.pos = scaledPos;

        typename NODE::template Nearest<V::kCount, D> nearest;
        bool floorCellsDone = false, done = false;
        if constexpr( kFloorFirst<V, D> )
        {
            floorCellsDone = ShouldSearchFloorFirst( in );
            done = floorCellsDone && SearchFloorCells( in, nearest );
        }
        if( !done )
        {
            // Only MinkowskiSum1_5 has its own variant and doesn't use Pow
            if constexpr( D == 2 && ( V::kFixed || !V::kMinkowski ) ) PlainSearch2D( in, nearest, floorCellsDone );
            else PrunedSearch( in, nearest, floorCellsDone );
        }
        return DispatchClass<Generator, SIMD>::ToGenResult( self->Output( in, nearest ) );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<CellularValue, SIMD> final : public virtual CellularValue, public DispatchClass<Cellular<>, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    void OnSettingChanged() final { this->template SelectKernels<DispatchClass>(); }

public:
    static constexpr int kMaxCount = kMaxDistanceCount;

    template<int COUNT, int D>
    using Nearest = NearestHashes<COUNT, D>;

    FS_FORCEINLINE int LastIndex() const
    {
        return mValueIndex;
    }

    template<typename V, int D>
    FS_FORCEINLINE float32v Output( const CellQuery<V, D>& in, const Nearest<V::kCount, D>& nearest ) const
    {
        return this->ScaleOutput( this, CellValue( ValueAt( nearest.hash, in.Last() ) ), -kValueBounds, kValueBounds );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<CellularDistance, SIMD> final : public virtual CellularDistance, public DispatchClass<Cellular<>, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    void OnSettingChanged() final { this->template SelectKernels<DispatchClass>(); }

public:
    static constexpr int kMaxCount = kMaxDistanceCount;

    template<int COUNT, int D>
    using Nearest = NearestDistances<COUNT, D>;

    // The largest distance index the output depends on
    FS_FORCEINLINE int LastIndex() const
    {
        return std::max( mDistanceIndex0, mReturnType == ReturnType::Index0 ? 0 : mDistanceIndex1 );
    }

    // The distance of the metric's value
    template<typename V, int D>
    FS_FORCEINLINE float32v DistanceAt( const CellQuery<V, D>& in, const Nearest<V::kCount, D>& nearest, int index ) const
    {
        float32v distance = ValueAt( nearest.distance, index );
        if constexpr( V::kMinkowski )
        {
            return in.Metric() == DistanceMetric::Minkowski ? distance : MinkowskiRoot( distance, in.minkowskiP );
        }
        return in.Metric() == DistanceMetric::LengthSquared && this->mSquareRoot ? FastLengthSqrt( distance ) : distance;
    }

    template<typename V, int D>
    FS_FORCEINLINE float32v Output( const CellQuery<V, D>& in, const Nearest<V::kCount, D>& nearest ) const
    {
        constexpr float kMaxDist = ( 1 + kCellJitter<D> ) * ( 1 + kCellJitter<D> );

        float32v distance0 = DistanceAt( in, nearest, mDistanceIndex0 );
        if( mReturnType == ReturnType::Index0 )
        {
            return this->ScaleOutput( this, distance0, 0, kMaxDist );
        }

        // Index1 is only tracked when the return type uses it
        float32v distance1 = DistanceAt( in, nearest, mDistanceIndex1 );
        switch( mReturnType )
        {
        default:
            return this->ScaleOutput( this, distance0, 0, kMaxDist );
        case ReturnType::Index0Add1:
            return this->ScaleOutput( this, distance0 + distance1, 0, kMaxDist * 2 );
        case ReturnType::Index0Sub1:
            return this->ScaleOutput( this, FS::Abs( distance0 - distance1 ), 0, kMaxDist );
        case ReturnType::Index0Mul1:
            return this->ScaleOutput( this, distance0 * distance1, 0, kMaxDist * kMaxDist );
        case ReturnType::Index0Div1:
            return this->ScaleOutput( this, distance0 * FS::Reciprocal( distance1 ), 0, kMaxDist );
        }
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<CellularLookup, SIMD> final : public virtual CellularLookup, public DispatchClass<Cellular<Seeded<ScalableGenerator>>, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    void OnSettingChanged() final { this->template SelectKernels<DispatchClass>(); }

public:
    static constexpr int kMaxCount = 1;

    template<int COUNT, int D>
    using Nearest = NearestPoint<COUNT, D>;

    FS_FORCEINLINE int LastIndex() const
    {
        return 0;
    }

    template<typename V, int D>
    FS_FORCEINLINE float32v Output( const CellQuery<V, D>& in, const Nearest<V::kCount, D>& nearest ) const
    {
        return Lookup( in.sourceSeed, nearest.point, std::make_index_sequence<D>{} );
    }

private:
    template<size_t N, size_t... I>
    FS_FORCEINLINE float32v Lookup( int32v seed, const std::array<float32v, N>& point, std::index_sequence<I...> ) const
    {
        return this->GetSourceValue( mLookup, seed + int32v( SeedSteps( 1 ) ), ( point[I] * float32v( mScale ) )... );
    }
};
