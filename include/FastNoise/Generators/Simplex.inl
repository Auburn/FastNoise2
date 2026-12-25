#include "Simplex.h"
#include "SimplexLattice.inl"

namespace FastNoise
{
    // Sums the gradient ramps of the vertices of a lattice walk
    template<typename F, typename I>
    struct GradientDotSum
    {
        F value = F( 0 );

        template<typename... D>
        FS_FORCEINLINE void operator()( I key, F falloff, D... offset )
        {
            value = Fused::FMulAdd( falloff, GetGradientDotPerlin( HashPrimesHB( key ), offset... ), value );
        }
    };
}

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Simplex, SIMD> final : public virtual Simplex, public DispatchClass<VariableRange<Seeded<ScalableGenerator>>, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, P... pos ) const
    {
        seed += int32v( mSeedOffset );
        this->ScalePositions( this, pos... );

        float32v value = SumSimplexVertices<GradientDotSum<float32v, int32v>>( seed, pos... );

        constexpr float kBounding[] = { 0.0261208079755306243896484375f, 0.030586399137973785400390625f, 0.036730043590068817138671875f }; // 2D, 3D, 4D
        constexpr float kBound = kBounding[sizeof...( P ) - 2];

        return this->ScaleOutput( this, value, -kBound, kBound );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<SuperSimplex, SIMD> final : public virtual SuperSimplex, public DispatchClass<VariableRange<Seeded<ScalableGenerator>>, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, P... pos ) const
    {
        seed += int32v( mSeedOffset );
        this->ScalePositions( this, pos... );

        float32v value = SumSuperSimplexVertices<GradientDotSum<float32v, int32v>>( seed, pos... );

        constexpr float kBounding[] = { 0.14084912836551666259765625f, 0.0069091119803488254547119140625f, 0.011310013942420482635498046875f }; // 2D, 3D, 4D
        constexpr float kBound = kBounding[sizeof...( P ) - 2];

        return this->ScaleOutput( this, value, -kBound, kBound );
    }
};
