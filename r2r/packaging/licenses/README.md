# Supplemental binary dependency notices

`openssl-1.1-copyright` preserves the OpenSSL 1.1 notices from Ubuntu's
`libssl1.1` package. Python builds used by supported distributions can depend on
this ABI even when the build host primarily uses OpenSSL 3. The packaging script
also copies the target system's dependency copyright texts, common license texts,
and each bundled interpreter's own `LICENSE.txt`.
