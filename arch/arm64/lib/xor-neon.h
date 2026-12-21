// SPDX-License-Identifier: GPL-2.0-only
/*
 * arch/arm64/lib/xor-neon.h
 *
 * Authors: Jackie Liu <liuyun01@kylinos.cn>
 * Copyright (C) 2018,Tianjin KYLIN Information Technology Co., Ltd.
 */

void xor_arm64_neon_2(unsigned long bytes, unsigned long * __restrict p1,
	const unsigned long * __restrict p2);
void xor_arm64_neon_3(unsigned long bytes, unsigned long * __restrict p1,
	const unsigned long * __restrict p2,
	const unsigned long * __restrict p3);
void xor_arm64_neon_4(unsigned long bytes, unsigned long * __restrict p1,
	const unsigned long * __restrict p2,
	const unsigned long * __restrict p3,
	const unsigned long * __restrict p4);
void xor_arm64_neon_5(unsigned long bytes, unsigned long * __restrict p1,
	const unsigned long * __restrict p2,
	const unsigned long * __restrict p3,
	const unsigned long * __restrict p4,
	const unsigned long * __restrict p5);
void xor_arm64_eor3_3(unsigned long bytes,
	unsigned long * __restrict p1,
	const unsigned long * __restrict p2,
	const unsigned long * __restrict p3);
void xor_arm64_eor3_4(unsigned long bytes,
	unsigned long * __restrict p1,
	const unsigned long * __restrict p2,
	const unsigned long * __restrict p3,
	const unsigned long * __restrict p4);
void xor_arm64_eor3_5(unsigned long bytes,
	unsigned long * __restrict p1,
	const unsigned long * __restrict p2,
	const unsigned long * __restrict p3,
	const unsigned long * __restrict p4,
	const unsigned long * __restrict p5);
