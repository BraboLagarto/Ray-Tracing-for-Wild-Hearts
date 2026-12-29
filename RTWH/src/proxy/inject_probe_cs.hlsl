RWByteAddressBuffer gOut : register(u0);

[numthreads(1, 1, 1)]
void main()
{
    gOut.Store(0, 0x52545748u); // "RTWH" proof-of-injection marker
}
