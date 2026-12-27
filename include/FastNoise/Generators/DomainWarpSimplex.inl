#include "DomainWarpSimplex.h"
#include "SimplexLattice.inl"

// The products for a 4D vertex stay calls: SuperSimplex has 15 of them, inlined MSVC takes 6 times as long to compile the warps for AVX512.
// Except on GCC, which passes float32v arguments through memory
#if defined( __GNUC__ ) && !defined( __clang__ )
#define FN_WARP_PRODUCT_4D FS_FORCEINLINE static void
#else
#define FN_WARP_PRODUCT_4D static void FS_VECTORCALL
#endif

namespace FastNoise
{
    // Every vertex of the lattice walk adds a vector, its falloff times a product of the offset from the vertex:
    //   OrthogonalGradientMatrix   the product with an orthogonal matrix, AddMatrixProduct()
    //   GradientOuterProduct       the dot product with a gradient times another vector, the outer vector, AddOuterProduct()
    // The matrix or both vectors are picked by the vertex's hash, its top bits are the best mixed

    // The unit vector at 45 * ( index & 7 ) degrees, plus 22.5 degrees if HALF_STEP
    template<bool HALF_STEP, typename F, typename I>
    FS_FORCEINLINE static std::array<F, 2> UnitVector8( I index )
    {
        // The vectors 0 and 1. The others are these two rotated by 90, 180 and 270 degrees
        constexpr float x0 = HALF_STEP ? 0.9238795325112867f : 1.0f, x1 = HALF_STEP ? 0.3826834323650898f : 0.7071067811865476f;
        constexpr float y0 = HALF_STEP ? 0.3826834323650898f : 0.0f, y1 = HALF_STEP ? 0.9238795325112867f : 0.7071067811865476f;

        if constexpr( F::FeatureFlags & ( FastSIMD::FeatureFlag::AVX2 | FastSIMD::FeatureFlag::AARCH64 ) )
        {
            static constexpr float kX[] = { x0, x1, -y0, -y1, -x0, -x1, y0, y1 };
            static constexpr float kY[] = { y0, y1, x0, x1, -y0, -y1, -x0, -x1 };
            return { LookUp<F>( kX, index ), LookUp<F>( kY, index ) };
        }
        else
        {
            I odd = index << 31, rotate90 = index << 30;
            F x = FS::SelectHighBit( odd, F( x1 ), F( x0 ) );
            F y = FS::SelectHighBit( odd, F( y1 ), F( y0 ) );

            return {
                FlipSign( FS::SelectHighBit( rotate90, -y, x ), index, 2 ),
                FlipSign( FS::SelectHighBit( rotate90, x, y ), index, 2 )
            };
        }
    }

    // 2D: a rotation by a multiple of 45 degrees and a reflection
    template<typename F, typename I>
    FS_FORCEINLINE static void AddMatrixProduct( std::array<F, 2>& value, I hash, F falloff, F x, F y )
    {
        I index = hash >> 28;
        auto [cos, sin] = UnitVector8<false, F>( index );

        value[0] = Fused::FMulAdd( falloff, Fused::FNMulAdd( y, sin, x * cos ), value[0] );
        value[1] = Fused::FMulAdd( FlipSign( falloff, index, 3 ), Fused::FMulAdd( y, cos, x * sin ), value[1] );
    }

    // The 3D and 4D matrices are a choice of the identity or a fixed matrix without zeros, that keeps the rows from all being along an
    // axis, then a permutation of the axes and a sign for each. The sign of the last input doubles the directions of the fixed matrix.
    // 3D: the fixed matrix is ( 2, 2, -1 ), ( 2, -1, 2 ), ( -1, 2, 2 ), all / 3. The permutation is a rotation
    template<typename F, typename I>
    FS_FORCEINLINE static void AddMatrixProduct( std::array<F, 3>& value, I hash, F falloff, F x, F y, F z )
    {
        I index = hash >> 21;
        z = FlipSign( z, index, 0 );

        I useFixed = index << 30;
        F sum = ( x + y + z ) * F( 2.0f / 3.0f );
        F x1 = FS::SelectHighBit( useFixed, sum - z, x );
        F y1 = FS::SelectHighBit( useFixed, sum - y, y );
        F z1 = FS::SelectHighBit( useFixed, sum - x, z );

        // Rotate by the third of its range that the hash is in
        constexpr int kThird = INT_MAX / 3;
        auto rotate = hash > I( ~kThird );
        auto rotateTwice = hash > I( kThird );
        F x2 = FS::Select( rotateTwice, z1, FS::Select( rotate, y1, x1 ) );
        F y2 = FS::Select( rotateTwice, x1, FS::Select( rotate, z1, y1 ) );
        F z2 = FS::Select( rotateTwice, y1, FS::Select( rotate, x1, z1 ) );

        value[0] = Fused::FMulAdd( FlipSign( falloff, index, 2 ), x2, value[0] );
        value[1] = Fused::FMulAdd( FlipSign( falloff, index, 3 ), y2, value[1] );
        value[2] = Fused::FMulAdd( FlipSign( falloff, index, 4 ), z2, value[2] );
    }

    // 4D: the fixed matrix is a Hadamard matrix / 2. The permutation swaps x with y and z with w, and / or xy with zw
    template<typename F, typename I>
    FN_WARP_PRODUCT_4D AddMatrixProduct( std::array<F, 4>& value, I hash, F falloff, F x, F y, F z, F w )
    {
        I index = hash >> 21;
        w = FlipSign( w, index, 0 );

        I useFixed = index << 23;
        F sumXY = x + y, diffXY = x - y;
        F sumZW = z + w, diffZW = z - w;
        F x1 = FS::SelectHighBit( useFixed, sumXY + sumZW, x );
        F y1 = FS::SelectHighBit( useFixed, diffXY + diffZW, y );
        F z1 = FS::SelectHighBit( useFixed, sumXY - sumZW, z );
        F w1 = FS::SelectHighBit( useFixed, diffXY - diffZW, w );
        falloff *= FS::SelectHighBit( useFixed, F( 0.5f ), F( 1 ) );

        F x2 = FS::SelectHighBit( hash, y1, x1 );
        F y2 = FS::SelectHighBit( hash, x1, y1 );
        F z2 = FS::SelectHighBit( hash, w1, z1 );
        F w2 = FS::SelectHighBit( hash, z1, w1 );

        I swapPairs = index << 22;
        value[0] = Fused::FMulAdd( FlipSign( falloff, index, 1 ), FS::SelectHighBit( swapPairs, z2, x2 ), value[0] );
        value[1] = Fused::FMulAdd( FlipSign( falloff, index, 2 ), FS::SelectHighBit( swapPairs, w2, y2 ), value[1] );
        value[2] = Fused::FMulAdd( FlipSign( falloff, index, 3 ), FS::SelectHighBit( swapPairs, x2, z2 ), value[2] );
        value[3] = Fused::FMulAdd( FlipSign( falloff, index, 4 ), FS::SelectHighBit( swapPairs, y2, w2 ), value[3] );
    }

    // 2D: both are one of 8 unit vectors
    template<typename F, typename I>
    FS_FORCEINLINE static void AddOuterProduct( std::array<F, 2>& value, I hash, F falloff, F x, F y )
    {
        auto [gradientX, gradientY] = UnitVector8<true, F>( hash >> 29 );
        auto [outerX, outerY] = UnitVector8<true, F>( hash >> 26 );

        falloff *= Fused::FMulAdd( y, gradientY, x * gradientX );
        value[0] = Fused::FMulAdd( falloff, outerX, value[0] );
        value[1] = Fused::FMulAdd( falloff, outerY, value[1] );
    }

    // 3D: both are an edge midpoint of a cube, ( +-1, +-1, 0 ) and permutations
    template<typename F, typename I>
    FS_FORCEINLINE static void AddOuterProduct( std::array<F, 3>& value, I hash, F falloff, F x, F y, F z )
    {
        hash ^= hash >> 15; // The outer vector uses the low bits
        hash = FS::BitShiftRightZeroExtend( hash, 1 );
        I gradient = FS::BitShiftRightZeroExtend( hash * I( 12 >> 2 ), 28 ); // [0,12)
        I outer = ( hash * I( 0xAAAAAAAB ) ) & I( 0xC0000003 ); // [0,12) in bits 0,1,30,31 // ( -4LL << 30 ) / 3 )
        outer |= outer >> 28;

        if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AVX512_F )
        {
            F gX = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), gradient, FS::Constant<float>( 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 0, 0, 0, 0 ) );
            F gY = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), gradient, FS::Constant<float>( 1, 1, -1, -1, 0, 0, 0, 0, 1, -1, 1, -1, 0, 0, 0, 0 ) );
            F gZ = FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), gradient, FS::Constant<float>( 0, 0, 0, 0, 1, 1, -1, -1, 1, 1, -1, -1, 0, 0, 0, 0 ) );

            falloff *= FS::FMulAdd( gZ, z, FS::FMulAdd( y, gY, x * gX ) );

            value[0] = FS::FMulAdd( falloff, FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), outer, FS::Constant<float>( 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 0, 0, 0, 0 ) ), value[0] );
            value[1] = FS::FMulAdd( falloff, FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), outer, FS::Constant<float>( 1, 1, -1, -1, 0, 0, 0, 0, 1, -1, 1, -1, 0, 0, 0, 0 ) ), value[1] );
            value[2] = FS::FMulAdd( falloff, FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), outer, FS::Constant<float>( 0, 0, 0, 0, 1, 1, -1, -1, 1, 1, -1, -1, 0, 0, 0, 0 ) ), value[2] );
        }
        else
        {
            // Bits 0 and 1 are the signs of the axes that aren't 0. Those are xy for [0,4), xz for [4,8) and yz for [8,12)
            F first = FS::SelectHighBit( gradient << 28, y, x );
            F second = FS::Select( gradient >= I( 4 ), z, y );
            falloff *= FlipSign( first, gradient, 0 ) + FlipSign( second, gradient, 1 );

            outer &= I( 0xF );
            F signed0 = FlipSign( falloff, outer, 0 );
            F signed1 = FlipSign( falloff, outer, 1 );
            auto notYZ = outer < I( 8 );
            auto notXY = outer >= I( 4 );

            value[0] = FS::MaskedAdd( notYZ, value[0], signed0 );
            value[1] = FS::InvMaskedAdd( notYZ & notXY, value[1], FS::Select( notXY, signed0, signed1 ) );
            value[2] = FS::MaskedAdd( notXY, value[2], signed1 );
        }
    }

    // 4D: both are a vector of Perlin 4D, ( +-1, +-1, +-1, 0 ) and permutations
    template<typename F, typename I>
    FN_WARP_PRODUCT_4D AddOuterProduct( std::array<F, 4>& value, I hash, F falloff, F x, F y, F z, F w )
    {
        falloff *= GetGradientDotPerlin( hash, x, y, z, w );

        // Bits 0 to 2 are the signs of the axes that aren't 0 in order, bits 3 and 4 the axis that is
        I index = hash >> 22;
        F signed0 = FlipSign( falloff, index, 0 );
        F signed1 = FlipSign( falloff, index, 1 );
        F signed2 = FlipSign( falloff, index, 2 );

        I zeroAxis = index & I( 3 << 3 );
        auto zeroX = zeroAxis == I( 0 );
        auto zeroW = zeroAxis == I( 3 << 3 );
        I zeroZOrW = index << 27;

        value[0] = FS::InvMaskedAdd( zeroX, value[0], signed0 );
        value[1] += FS::SelectHighBit( zeroZOrW, signed1, FS::Masked( zeroX, signed0 ) );
        value[2] += FS::SelectHighBit( zeroZOrW, FS::Masked( zeroW, signed2 ), signed1 );
        value[3] = FS::InvMaskedAdd( zeroW, value[3], signed2 );
    }

    // Sums the vectors of the vertices of a lattice walk
    template<VectorizationScheme SCHEME, size_t N, typename F, typename I>
    struct WarpVectorSum
    {
        std::array<F, N> value;

        FS_FORCEINLINE WarpVectorSum() { value.fill( F( 0 ) ); }

        template<typename... D>
        FS_FORCEINLINE void operator()( I key, F falloff, D... offset )
        {
            if constexpr( SCHEME == VectorizationScheme::OrthogonalGradientMatrix ) AddMatrixProduct( value, HashPrimesHB( key ), falloff, offset... );
            else AddOuterProduct( value, HashPrimesHB( key ), falloff, offset... );
        }
    };

    // The warp vector of both nodes, at most 1 long
    template<VectorizationScheme SCHEME, bool SUPER, typename... P>
    FS_FORCEINLINE static std::array<float32v, sizeof...( P )> SimplexWarpVector( int32v seed, P... pos )
    {
        constexpr int N = sizeof...( P );
        constexpr double kBounding[2][2][3] = { // 2D, 3D, 4D
            { { 99.2043346, 39.8816903, 43.6732089 }, // Simplex, OrthogonalGradientMatrix
              { 100.040101, 32.69428253173828125 / kRoot2, 15.7187556 } }, // Simplex, GradientOuterProduct
            { { 18.2335248, 184.384454, 138.028888 }, // SuperSimplex, OrthogonalGradientMatrix
              { 18.5526678, 144.736422163332608 / kRoot2, 51.0465794 } } }; // SuperSimplex, GradientOuterProduct

        using Sum = WarpVectorSum<SCHEME, N, float32v, int32v>;
        std::array<float32v, N> value;
        if constexpr( SUPER ) value = SumSuperSimplexVertices<Sum>( seed, pos... );
        else value = SumSimplexVertices<Sum>( seed, pos... );

        // The 3D outer products are reflected, that matches the gradient orientation
        if constexpr( SCHEME == VectorizationScheme::GradientOuterProduct && N == 3 )
        {
            float32v delta = float32v( -2.0f / 3.0f ) * ( value[0] + value[1] + value[2] );
            for( float32v& v : value ) v += delta;
        }
        for( float32v& v : value ) v *= float32v( (float)kBounding[SUPER][(int)SCHEME][N - 2] );
        return value;
    }

    template<bool SUPER, typename... P>
    FS_FORCEINLINE static std::array<float32v, sizeof...( P )> SimplexWarpVector( VectorizationScheme scheme, int32v seed, P... pos )
    {
        if( scheme == VectorizationScheme::GradientOuterProduct )
        {
            return SimplexWarpVector<VectorizationScheme::GradientOuterProduct, SUPER>( seed, pos... );
        }
        return SimplexWarpVector<VectorizationScheme::OrthogonalGradientMatrix, SUPER>( seed, pos... );
    }
}

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<DomainWarpSimplex, SIMD> final : public virtual DomainWarpSimplex, public DispatchClass<DomainWarp, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return this->template WarpGenT<DispatchClass>( seed, pos... );
    }

public:
    template<typename... P>
    FS_FORCEINLINE std::array<float32v, sizeof...( P )> WarpVector( int32v seed, P... pos ) const
    {
        return SimplexWarpVector<false>( mVectorizationScheme, seed, pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<DomainWarpSuperSimplex, SIMD> final : public virtual DomainWarpSuperSimplex, public DispatchClass<DomainWarp, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return this->template WarpGenT<DispatchClass>( seed, pos... );
    }

public:
    template<typename... P>
    FS_FORCEINLINE std::array<float32v, sizeof...( P )> WarpVector( int32v seed, P... pos ) const
    {
        return SimplexWarpVector<true>( mVectorizationScheme, seed, pos... );
    }
};
