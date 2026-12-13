#pragma once
// Naive reference cblas for the gradient-check driver (row-major only): the
// driver checks autograd, not BLAS, and needs no OpenBLAS headers this way.
enum CBLAS_ORDER { CblasRowMajor = 101, CblasColMajor = 102 };
enum CBLAS_TRANSPOSE { CblasNoTrans = 111, CblasTrans = 112 };
inline void cblas_sgemm(CBLAS_ORDER, CBLAS_TRANSPOSE ta, CBLAS_TRANSPOSE tb, int M, int N, int K,
                        float alpha, const float* A, int lda, const float* B, int ldb,
                        float beta, float* C, int ldc) {
  for (int i = 0; i < M; i++) for (int j = 0; j < N; j++) {
    double acc = 0;
    for (int k = 0; k < K; k++) {
      float a = ta == CblasNoTrans ? A[i * lda + k] : A[k * lda + i];
      float b = tb == CblasNoTrans ? B[k * ldb + j] : B[j * ldb + k];
      acc += (double)a * b;
    }
    C[i * ldc + j] = (float)(alpha * acc + (beta == 0 ? 0 : beta * C[i * ldc + j]));
  }
}
inline float cblas_sdot(int n, const float* x, int incx, const float* y, int incy) {
  double s = 0; for (int i = 0; i < n; i++) s += (double)x[i * incx] * y[i * incy]; return (float)s;
}
