# optee_rawfs

Copy of edk2-sunxi `Silicon/Common/Library/OpteeRawFs` (OpteeRawFs, OpteeSuppFs,
OpteeMsgClient). Plain C99 with no OS dependencies. The UEFI supplicant
(OpteeSupplicantLib), the Linux tee-supplicant `--rawfs` backend and
`sunxi_optee` all share this code, so they all read and write the same on-disk
format.

Make changes in edk2-sunxi first and run its host tests there (TestOpteeRawFs,
TestOpteeSuppFs, TestOpteeMsgClient). Then copy the files here unchanged.
