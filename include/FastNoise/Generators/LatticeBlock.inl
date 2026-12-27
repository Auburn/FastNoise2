#pragma once
#include <array>
#include <type_traits>
#include <utility>

#include "Utils.inl"

namespace FastNoise
{
    // On uniform grids all lanes of a vector usually share one lattice row, the cells around them are then in one small block of the
    // lattice. Noises evaluate that block once per vector and let each lane look its own values up. The helpers here check if a vector
    // has such a block and do the lookup

    // First or second half of a, both are a itself if that is one register: a native one, on AArch64 a whole int32v or float32v because
    // its table lookups read two native registers
    template<int HALF = 0, typename T>
    FS_FORCEINLINE static const auto& LatticeBlockNative( const T& a )
    {
        if constexpr( FS::IsNativeV<T> || ( T::FeatureFlags & FastSIMD::FeatureFlag::AARCH64 ) ) return a;
        else if constexpr( HALF == 0 ) return a.v0;
        else return a.v1;
    }

    template<typename T>
    using LatticeBlockNativeT = std::decay_t<decltype( LatticeBlockNative( std::declval<T>() ) )>;

    // Lane 0 in every lane of a native register
    template<typename I>
    FS_FORCEINLINE static auto LatticeBlockBroadcast( const I& a )
    {
        return LatticeBlockNativeT<I>( FS::Extract0( a ) );
    }

    // Native register that is 0 if every lane of a equals lane 0
    template<typename I>
    FS_FORCEINLINE static auto LatticeBlockDiff( const I& a )
    {
        auto b = LatticeBlockBroadcast( a );
        return ( LatticeBlockNative<0>( a ) ^ b ) | ( LatticeBlockNative<1>( a ) ^ b );
    }

    // True if all lanes share lane 0's seed and pos and their x is in lane 0's x + [0, 2], xOffset = x - lane 0's x
    // (a block is 4 points wide in x, so it has every lane's x and x + 1 corners)
    template<typename I, typename... P>
    FS_FORCEINLINE static bool IsLatticeBlock( I& xOffset, const I& seed, const I& x, const P&... pos )
    {
        using N = LatticeBlockNativeT<I>;
        xOffset = x - I( FS::Extract0( x ) );

        // In range if neither min nor max + 1 have bits outside 3. Reducing the halves to one register before the compare,
        // checking both measured a few percent slower on AVX2
        N offset0 = LatticeBlockNative<0>( xOffset ), offset1 = LatticeBlockNative<1>( xOffset );
        N range = FS::Min( offset0, offset1 ) | ( FS::Max( offset0, offset1 ) + N( 1 ) );

        return !FS::AnyMask( ( ( range & N( ~3 ) ) | LatticeBlockDiff( seed ) | ( LatticeBlockDiff( pos ) | ... ) ) != N( 0 ) );
    }

    // Per lane lookup in a LatticeBlockNative() register, index = lane of the table. Needs SSE4.1 or AArch64
    template<typename F, typename T, typename I>
    FS_FORCEINLINE static F LatticeBlockPermute( const T& table, const I& index )
    {
        if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AVX512_F )
        {
            return FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm512_permutexvar_ps ), index, table );
        }
        else if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AVX2 )
        {
            return FS::NativeExec<F>( FS_BIND_INTRINSIC( _mm256_permutevar8x32_ps ), table, index );
        }
        else
        {
            I bytes = index * I( 0x04040404 ) + I( 0x03020100 );
            if constexpr( F::FeatureFlags & FastSIMD::FeatureFlag::AARCH64 )
            {
                return FS::NativeExec<F>( []( auto t0, auto t1, auto i )
                {
                    auto b = vreinterpretq_u8_s32( i );
                    decltype( vuzpq_u8( b, b ) ) t = { { vreinterpretq_u8_f32( t0 ), vreinterpretq_u8_f32( t1 ) } }; // A uint8x16x2_t, x86 compilers don't know that name
                    return vreinterpretq_f32_u8( vqtbl2q_u8( t, b ) );
                }, table.v0, table.v1, bytes );
            }
            else
            {
                return FS::NativeExec<F>( []( auto t, auto i ) { return _mm_castsi128_ps( _mm_shuffle_epi8( _mm_castps_si128( t ), i ) ); }, table, bytes );
            }
        }
    }

    // The 2^D corners of every lane's cell, looked up in the block of lattice points around them. Corner C is on the upper side of axis A
    // if bit A of C is set, bit 0 = x. NOISE is described at GenLattice()
    // The block corners x + 4 * ( y + 2 * z + 4 * w ) are split into tables of one native register. Corners have to be visited in order,
    // only the table of the current one is kept
    template<typename NOISE, typename F, typename I, size_t... AXIS>
    struct LatticeBlock
    {
        using NF = LatticeBlockNativeT<F>;
        using NI = LatticeBlockNativeT<I>;
        using Table = decltype( NOISE::Corner( NOISE::Hash( NI(), NI() ), ( (void)AXIS, NF() )... ) );

        static constexpr int kLanes = (int)NI::ElementCount;
        static constexpr int kTableCorners = kLanes / 2;

        // Axes with both sides in one table
        template<int A>
        static constexpr bool kInTable = A == 0 || ( 2 << A ) < kLanes;

        I xOffset;
        F offsetX[2];
        NF offset[sizeof...( AXIS )];
        NI primed[sizeof...( AXIS )];

        // The seed combined with the axes in a table, they are the same for all tables. Clang doesn't find that common part by itself,
        // Perlin 4D measured 5% slower on AVX2 without it
        NI tableSeed;

        // The lanes only differ in x, a value that depends on the offset is split into slopeX * x offset + rest
        Table rest, slopeX;

        FS_FORCEINLINE LatticeBlock( const I& seed, const I* cell, const F* cellOffset, const I& xOffset ) :
            xOffset( xOffset ), offsetX{ cellOffset[0], cellOffset[0] - F( 1 ) }
        {
            ( ( offset[AXIS] = LatticeBlockNative( cellOffset[AXIS] ) ), ... );
            ( ( primed[AXIS] = ( AXIS ? LatticeBlockNative( cell[AXIS] ) : LatticeBlockBroadcast( cell[0] ) ) * NI( Primes::Lookup[AXIS] ) ), ... );
            tableSeed = LatticeBlockNative( seed ) ^ PrimedCorners<0, true>();
        }

        // Steps along axis A from lane 0's cell to the corners in a table, times SCALE
        template<typename N, int A, int TABLE, int SCALE, int... LANE>
        FS_FORCEINLINE static N Steps( std::integer_sequence<int, LANE...> )
        {
            return FS::Constant<typename N::ElementType, N::FeatureFlags>(
                (int)( (unsigned)SCALE * ( A == 0 ? LANE & 3 : ( TABLE * kLanes + LANE ) >> ( A + 1 ) & 1 ) )... );
        }

        // Primed coordinates of the corners in a table, combined for the axes with kInTable == IN_TABLE
        template<int TABLE, bool IN_TABLE>
        FS_FORCEINLINE NI PrimedCorners() const
        {
            std::make_integer_sequence<int, kLanes> lanes;
            return ( ( kInTable<AXIS> == IN_TABLE ? primed[AXIS] + Steps<NI, AXIS, TABLE, Primes::Lookup[AXIS]>( lanes ) : NI( 0 ) ) ^ ... );
        }

        template<int TABLE>
        FS_FORCEINLINE void InitTable()
        {
            std::make_integer_sequence<int, kLanes> lanes;
            auto hash = NOISE::Hash( tableSeed, PrimedCorners<TABLE, false>() );

            rest = NOISE::Corner( hash, ( AXIS ? offset[AXIS] - Steps<NF, AXIS, TABLE, 1>( lanes ) : NF( 0 ) )... );
            if constexpr( NOISE::kUsesOffset )
            {
                slopeX = NOISE::Corner( hash, NF( AXIS ? 0.0f : 1.0f )... );
            }
        }

        template<int C>
        FS_FORCEINLINE auto Corner()
        {
            if constexpr( C % kTableCorners == 0 )
            {
                InitTable<C / kTableCorners>();
            }
            return Corner( C );
        }

        // Corner c, in the current table
        FS_FORCEINLINE auto Corner( int c ) const
        {
            I index = xOffset + I( ( ( c & 1 ) + ( c >> 1 ) * 4 ) % kLanes );

            if constexpr( NOISE::kUsesOffset ) return Fused::FMulAdd( Lookup( slopeX, index ), offsetX[c & 1], Lookup( rest, index ) );
            else return Lookup( rest, index );
        }

        FS_FORCEINLINE static F Lookup( const NF& table, const I& index )
        {
            return LatticeBlockPermute<F>( table, index );
        }

        template<size_t N>
        FS_FORCEINLINE static std::array<F, N> Lookup( const std::array<NF, N>& tables, const I& index )
        {
            return Lookup( tables, index, std::make_index_sequence<N>{} );
        }

        template<size_t... V>
        FS_FORCEINLINE static std::array<F, sizeof...( V )> Lookup( const std::array<NF, sizeof...( V )>& tables, const I& index, std::index_sequence<V...> )
        {
            return { LatticeBlockPermute<F>( tables[V], index )... };
        }
    };
}
