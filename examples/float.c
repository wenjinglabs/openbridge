// Build without contraction to exercise separate rounded operations.
float blend(float a, float b, float scale) { return (a - b) * scale + b; }
double ratio(double a, double b) { return a / b; }
double weighted(int count, float scale, double base, int delta, float bias) {
    return (count * (double)scale + base) - (delta + (double)bias);
}
float narrow(double a) { return (float)a; }
double sum10(double a, double b, double c, double d, double e, double f,
             double g, double h, double i, double j) {
    return a+b+c+d+e+f+g+h+i+j;
}
float update(float *out, float a, float b) {
    float value = out[0] + a * b;
    out[1] = value;
    return -value;
}
// X0..X7 and V0..V7 exhaust independently. Ninth float precedes ninth int on stack.
double spill(float a, int i, float b, int j, float c, int k, float d, int l,
             float e, int m, float f, int n, float g, int o, float h, int p,
             float x, int r, double y) {
    return (double)(a+b+c+d+e+f+g+h+x) + y
        + ((double)i+j+k+l+m+n+o+p-r);
}
