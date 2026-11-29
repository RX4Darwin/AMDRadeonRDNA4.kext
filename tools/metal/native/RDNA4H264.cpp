// RDNA4H264: the H.264 front end (RDNA4H264.h). Section numbers are ITU-T H.264 (08/2021).
#include "RDNA4H264.h"

#include <algorithm>

namespace h264 {

std::vector<uint8_t> unescape(const uint8_t *nal, size_t size) {
	std::vector<uint8_t> out;
	out.reserve(size);
	for (size_t i = 0; i < size; i++) {
		if (i + 2 < size && nal[i] == 0 && nal[i + 1] == 0 && nal[i + 2] == 3) {
			out.push_back(0);
			out.push_back(0);
			i += 2;   // (the 03 dropped)
			continue;
		}
		out.push_back(nal[i]);
	}
	return out;
}

namespace {

// Bits of an RBSP, most significant first (7.2). A read past the end marks the reader bad and gives zeros.
class Bits {
public:
	Bits(const uint8_t *p, size_t n) : p_(p), n_(n) {
		last_ = n * 8;   // the rbsp_stop_one_bit: the last 1 bit in the payload
		while (last_ && !bit(last_ - 1))
			last_--;
		if (last_)
			last_--;
	}
	uint32_t u(int count) {
		uint32_t v = 0;
		for (int i = 0; i < count; i++) {
			if (pos_ >= n_ * 8) {
				bad_ = true;
				return 0;
			}
			v = v << 1 | bit(pos_++);
		}
		return v;
	}
	bool flag() { return u(1); }
	uint32_t ue() {   // 9.1
		int zeros = 0;
		while (!u(1)) {
			if (bad_ || ++zeros > 31) {
				bad_ = true;
				return 0;
			}
		}
		return zeros ? (1u << zeros) - 1 + u(zeros) : 0;
	}
	int32_t se() {   // 9.1.1
		const uint32_t k = ue();
		return k & 1 ? int32_t((k + 1) / 2) : -int32_t(k / 2);
	}
	bool moreData() const { return pos_ < last_; }   // more_rbsp_data()
	bool bad() const { return bad_; }

private:
	uint32_t bit(size_t at) const { return p_[at / 8] >> (7 - at % 8) & 1; }
	const uint8_t *p_;
	size_t n_, pos_ = 0, last_ = 0;
	bool bad_ = false;
};

// scaling_list() (7.3.2.1.1.1): false when the list is to take its default (useDefaultScalingMatrixFlag).
bool scalingList(Bits &b, uint8_t *list, int size) {
	int last = 8, next = 8;
	bool useDefault = false;
	for (int j = 0; j < size; j++) {
		if (next) {
			next = (last + b.se() + 256) % 256;
			useDefault = j == 0 && next == 0;
		}
		list[j] = uint8_t(next ? next : last);
		last = list[j];
	}
	return !useDefault;
}

void scalingLists(Bits &b, ScalingLists &s, int count) {
	for (int i = 0; i < count; i++) {
		if (!b.flag())
			continue;
		s.present |= uint16_t(1u << i);
		const bool ok = i < 6 ? scalingList(b, s.list4x4[i], 16) : scalingList(b, s.list8x8[i - 6], 64);
		if (!ok)
			s.useDefault |= uint16_t(1u << i);
	}
}

} // namespace

bool parseSps(const uint8_t *rbsp, size_t size, Sps &s) {   // 7.3.2.1.1
	Bits b(rbsp, size);
	s = Sps {};
	s.profileIdc = uint8_t(b.u(8));
	s.constraints = uint8_t(b.u(8));
	s.levelIdc = uint8_t(b.u(8));
	const uint32_t id = b.ue();
	if (id > 31)
		return false;
	s.id = uint8_t(id);
	switch (s.profileIdc) {
	case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138: case 139: case 134: case 135:
		s.chromaFormatIdc = uint8_t(b.ue());
		if (s.chromaFormatIdc == 3)
			s.separateColourPlane = b.flag();
		s.bitDepthLumaMinus8 = uint8_t(b.ue());
		s.bitDepthChromaMinus8 = uint8_t(b.ue());
		s.qpprimeYZeroTransformBypass = b.flag();
		s.scalingMatrixPresent = b.flag();
		if (s.scalingMatrixPresent)
			scalingLists(b, s.scaling, s.chromaFormatIdc != 3 ? 8 : 12);
		break;
	default:
		break;
	}
	s.log2MaxFrameNumMinus4 = uint8_t(b.ue());
	s.pocType = uint8_t(b.ue());
	if (s.log2MaxFrameNumMinus4 > 12 || s.pocType > 2)
		return false;
	if (s.pocType == 0) {
		s.log2MaxPocLsbMinus4 = uint8_t(b.ue());
		if (s.log2MaxPocLsbMinus4 > 12)
			return false;
	} else if (s.pocType == 1) {
		s.deltaPicOrderAlwaysZero = b.flag();
		s.offsetForNonRefPic = b.se();
		s.offsetForTopToBottomField = b.se();
		const uint32_t n = b.ue();
		if (n > 255)
			return false;
		for (uint32_t i = 0; i < n; i++)
			s.offsetForRefFrame.push_back(b.se());
	}
	s.maxNumRefFrames = uint8_t(std::min(b.ue(), 16u));
	s.gapsInFrameNumAllowed = b.flag();
	s.widthInMbsMinus1 = b.ue();
	s.heightInMapUnitsMinus1 = b.ue();
	s.frameMbsOnly = b.flag();
	if (!s.frameMbsOnly)
		s.mbAdaptiveFrameField = b.flag();
	s.direct8x8Inference = b.flag();
	s.frameCropping = b.flag();
	if (s.frameCropping) {
		s.cropLeft = b.ue();
		s.cropRight = b.ue();
		s.cropTop = b.ue();
		s.cropBottom = b.ue();
	}
	s.vuiPresent = b.flag();   // (its contents are not needed to decode)
	s.valid = !b.bad();
	return s.valid;
}

bool parsePps(const uint8_t *rbsp, size_t size, const Sps *spsById, Pps &p) {   // 7.3.2.2
	Bits b(rbsp, size);
	p = Pps {};
	const uint32_t id = b.ue(), spsId = b.ue();
	if (id > 255 || spsId > 31)
		return false;
	p.id = uint8_t(id);
	p.spsId = uint8_t(spsId);
	p.entropyCodingMode = b.flag();
	p.bottomFieldPicOrderInFramePresent = b.flag();
	p.numSliceGroupsMinus1 = b.ue();
	if (p.numSliceGroupsMinus1)   // slice groups (FMO, Baseline/Extended only): not decoded here
		return false;
	p.numRefIdxL0DefaultActiveMinus1 = uint8_t(std::min(b.ue(), 31u));
	p.numRefIdxL1DefaultActiveMinus1 = uint8_t(std::min(b.ue(), 31u));
	p.weightedPred = b.flag();
	p.weightedBipredIdc = uint8_t(b.u(2));
	p.picInitQpMinus26 = int8_t(b.se());
	p.picInitQsMinus26 = int8_t(b.se());
	p.chromaQpIndexOffset = int8_t(b.se());
	p.deblockingFilterControlPresent = b.flag();
	p.constrainedIntraPred = b.flag();
	p.redundantPicCntPresent = b.flag();
	p.secondChromaQpIndexOffset = p.chromaQpIndexOffset;
	if (b.moreData()) {
		p.transform8x8Mode = b.flag();
		p.scalingMatrixPresent = b.flag();
		if (p.scalingMatrixPresent) {
			const Sps &sps = spsById[spsId];
			const int chroma = sps.valid ? sps.chromaFormatIdc : 1;
			scalingLists(b, p.scaling, 6 + (chroma != 3 ? 2 : 6) * p.transform8x8Mode);
		}
		p.secondChromaQpIndexOffset = int8_t(b.se());
	}
	p.valid = !b.bad();
	return p.valid;
}

bool parseSlice(const uint8_t *rbsp, size_t size, uint8_t nalType, uint8_t nalRefIdc, const Sps *spsById, const Pps *ppsById,
                Slice &s) {   // 7.3.3, as far as dec_ref_pic_marking()
	Bits b(rbsp, size);
	s = Slice {};
	s.nalType = nalType;
	s.nalRefIdc = nalRefIdc;
	s.firstMb = b.ue();
	s.type = b.ue() % 5;
	const uint32_t ppsId = b.ue();
	if (ppsId > 255 || !ppsById[ppsId].valid)
		return false;
	s.ppsId = uint8_t(ppsId);
	const Pps &pps = ppsById[ppsId];
	const Sps &sps = spsById[pps.spsId];
	if (!sps.valid)
		return false;
	if (sps.separateColourPlane)
		b.u(2);   // colour_plane_id
	s.frameNum = b.u(sps.log2MaxFrameNumMinus4 + 4);
	if (!sps.frameMbsOnly) {
		s.fieldPic = b.flag();
		if (s.fieldPic)
			s.bottomField = b.flag();
	}
	if (s.idr())
		s.idrPicId = b.ue();
	if (sps.pocType == 0) {
		s.pocLsb = b.u(sps.log2MaxPocLsbMinus4 + 4);
		if (pps.bottomFieldPicOrderInFramePresent && !s.fieldPic)
			s.deltaPocBottom = b.se();
	}
	if (sps.pocType == 1 && !sps.deltaPicOrderAlwaysZero) {
		s.deltaPoc[0] = b.se();
		if (pps.bottomFieldPicOrderInFramePresent && !s.fieldPic)
			s.deltaPoc[1] = b.se();
	}
	if (pps.redundantPicCntPresent)
		b.ue();   // redundant_pic_cnt
	const bool p = s.type == 0 || s.type == 3, bslice = s.type == 1;
	if (bslice)
		b.flag();   // direct_spatial_mv_pred_flag
	uint32_t l0 = pps.numRefIdxL0DefaultActiveMinus1, l1 = pps.numRefIdxL1DefaultActiveMinus1;
	if (p || bslice) {
		if (b.flag()) {   // num_ref_idx_active_override_flag
			l0 = b.ue();
			if (bslice)
				l1 = b.ue();
		}
	}
	if (l0 > 31 || l1 > 31)
		return false;
	// ref_pic_list_modification() (7.3.3.1; nal types 20 and 21, MVC, are not decoded here).
	for (int list = 0; list < (bslice ? 2 : (p ? 1 : 0)); list++) {
		if (!b.flag())
			continue;
		for (int n = 0; n < 100; n++) {
			const uint32_t idc = b.ue();
			if (idc == 3 || b.bad())
				break;
			b.ue();   // abs_diff_pic_num_minus1 or long_term_pic_num
		}
	}
	// pred_weight_table() (7.3.3.2): read past.
	if ((pps.weightedPred && p) || (pps.weightedBipredIdc == 1 && bslice)) {
		const bool chroma = !sps.separateColourPlane && sps.chromaFormatIdc != 0;
		b.ue();   // luma_log2_weight_denom
		if (chroma)
			b.ue();   // chroma_log2_weight_denom
		for (int list = 0; list < (bslice ? 2 : 1); list++) {
			for (uint32_t i = 0; i <= (list ? l1 : l0); i++) {
				if (b.flag()) {
					b.se();
					b.se();
				}
				if (chroma && b.flag())
					for (int j = 0; j < 4; j++)
						b.se();
			}
		}
	}
	// dec_ref_pic_marking() (7.3.3.3).
	if (nalRefIdc) {
		if (s.idr()) {
			s.noOutputOfPriorPics = b.flag();
			s.longTermReference = b.flag();
		} else {
			s.adaptiveMarking = b.flag();
			for (int n = 0; s.adaptiveMarking && n < 66; n++) {
				Mmco m;
				m.op = b.ue();
				if (m.op == 0 || b.bad())
					break;
				if (m.op == 1 || m.op == 3)
					m.differenceOfPicNumsMinus1 = b.ue();
				if (m.op == 2)
					m.longTermPicNum = b.ue();
				if (m.op == 3 || m.op == 6)
					m.longTermFrameIdx = b.ue();
				if (m.op == 4)
					m.maxLongTermFrameIdxPlus1 = b.ue();
				s.mmcos.push_back(m);
			}
		}
	}
	return !b.bad();
}

// 8.2.4.1: PicNum of a short-term frame (FrameNumWrap), LongTermPicNum of a long-term one.
int32_t Dpb::picNum(const Sps &sps, const Ref &r, uint32_t currFrameNum) const {
	if (r.longTerm)
		return int32_t(r.longTermFrameIdx);
	return r.frameNum > currFrameNum ? int32_t(r.frameNum) - int32_t(sps.maxFrameNum()) : int32_t(r.frameNum);
}

bool Dpb::begin(const Sps &sps, const Pps &, const Slice &s, int32_t poc[2], int32_t &slot, std::vector<Ref> &refs) {
	if (s.idr())
		refs_.clear();
	// 8.2.1: TopFieldOrderCnt and BottomFieldOrderCnt of a frame.
	const bool ref = s.nalRefIdc != 0;
	if (sps.pocType == 0) {   // 8.2.1.1
		if (s.idr() || !havePrev_)
			prevPocMsb_ = prevPocLsb_ = 0;
		const int32_t maxLsb = 1 << (sps.log2MaxPocLsbMinus4 + 4), lsb = int32_t(s.pocLsb);
		int32_t msb = prevPocMsb_;
		if (lsb < prevPocLsb_ && prevPocLsb_ - lsb >= maxLsb / 2)
			msb = prevPocMsb_ + maxLsb;
		else if (lsb > prevPocLsb_ && lsb - prevPocLsb_ > maxLsb / 2)
			msb = prevPocMsb_ - maxLsb;
		poc[0] = msb + lsb;
		poc[1] = poc[0] + s.deltaPocBottom;
		curPocMsb_ = msb;
	} else {   // 8.2.1.2, 8.2.1.3
		const uint32_t prevOffset = prevHadMmco5_ ? 0 : prevFrameNumOffset_;
		if (s.idr() || !havePrev_)
			frameNumOffset_ = 0;
		else if (prevFrameNum_ > s.frameNum)
			frameNumOffset_ = prevOffset + sps.maxFrameNum();
		else
			frameNumOffset_ = prevOffset;
		if (sps.pocType == 1) {
			const uint32_t cycle = uint32_t(sps.offsetForRefFrame.size());
			int64_t absFrameNum = cycle ? int64_t(frameNumOffset_) + s.frameNum : 0;
			if (!ref && absFrameNum > 0)
				absFrameNum--;
			int64_t expected = 0;
			if (absFrameNum > 0) {
				int64_t deltaPerCycle = 0;
				for (int32_t o : sps.offsetForRefFrame)
					deltaPerCycle += o;
				expected = (absFrameNum - 1) / cycle * deltaPerCycle;
				for (uint32_t i = 0; i <= uint32_t((absFrameNum - 1) % cycle); i++)
					expected += sps.offsetForRefFrame[i];
			}
			if (!ref)
				expected += sps.offsetForNonRefPic;
			poc[0] = int32_t(expected + s.deltaPoc[0]);
			poc[1] = poc[0] + sps.offsetForTopToBottomField + s.deltaPoc[1];
		} else {
			const int32_t temp = s.idr() ? 0 : int32_t(2 * (frameNumOffset_ + s.frameNum)) - (ref ? 0 : 1);
			poc[0] = poc[1] = temp;
		}
	}
	curPoc_[0] = poc[0];
	curPoc_[1] = poc[1];
	// A slot no reference holds (the picture is decoded into one whether it is kept or not).
	slot = -1;
	for (uint32_t i = 0; i < slots_ && slot < 0; i++) {
		bool held = false;
		for (const Ref &r : refs_)
			held |= r.slot == int32_t(i);
		if (!held)
			slot = int32_t(i);
	}
	curSlot_ = slot;
	refs = refs_;
	return slot >= 0;
}

void Dpb::end(const Sps &sps, const Slice &s) {
	const bool ref = s.nalRefIdc != 0;
	bool mmco5 = false;
	if (ref) {
		Ref cur;
		cur.slot = curSlot_;
		cur.frameNum = s.frameNum;
		cur.poc[0] = curPoc_[0];
		cur.poc[1] = curPoc_[1];
		if (s.idr()) {   // 8.2.5.1
			refs_.clear();
			if (s.longTermReference) {
				cur.longTerm = true;
				cur.longTermFrameIdx = 0;
				maxLongTermFrameIdx_ = 0;
			} else {
				maxLongTermFrameIdx_ = -1;
			}
		} else if (s.adaptiveMarking) {   // 8.2.5.4
			const int32_t currPicNum = int32_t(s.frameNum);
			for (const Mmco &m : s.mmcos) {
				switch (m.op) {
				case 1: {   // a short-term picture no longer a reference
					const int32_t x = currPicNum - int32_t(m.differenceOfPicNumsMinus1 + 1);
					refs_.erase(std::remove_if(refs_.begin(), refs_.end(),
					                           [&](const Ref &r) { return !r.longTerm && picNum(sps, r, s.frameNum) == x; }),
					            refs_.end());
					break;
				}
				case 2:   // a long-term picture no longer a reference
					refs_.erase(std::remove_if(refs_.begin(), refs_.end(),
					                           [&](const Ref &r) { return r.longTerm && r.longTermFrameIdx == m.longTermPicNum; }),
					            refs_.end());
					break;
				case 3: {   // a short-term picture becomes long-term
					const int32_t x = currPicNum - int32_t(m.differenceOfPicNumsMinus1 + 1);
					refs_.erase(std::remove_if(refs_.begin(), refs_.end(),
					                           [&](const Ref &r) { return r.longTerm && r.longTermFrameIdx == m.longTermFrameIdx; }),
					            refs_.end());
					for (Ref &r : refs_)
						if (!r.longTerm && picNum(sps, r, s.frameNum) == x) {
							r.longTerm = true;
							r.longTermFrameIdx = m.longTermFrameIdx;
						}
					break;
				}
				case 4:   // the long-term index limit
					maxLongTermFrameIdx_ = int32_t(m.maxLongTermFrameIdxPlus1) - 1;
					refs_.erase(std::remove_if(refs_.begin(), refs_.end(),
					                           [&](const Ref &r) { return r.longTerm && int32_t(r.longTermFrameIdx) > maxLongTermFrameIdx_; }),
					            refs_.end());
					break;
				case 5:   // all references gone
					refs_.clear();
					maxLongTermFrameIdx_ = -1;
					mmco5 = true;
					break;
				case 6:   // the current picture becomes long-term
					refs_.erase(std::remove_if(refs_.begin(), refs_.end(),
					                           [&](const Ref &r) { return r.longTerm && r.longTermFrameIdx == m.longTermFrameIdx; }),
					            refs_.end());
					cur.longTerm = true;
					cur.longTermFrameIdx = m.longTermFrameIdx;
					break;
				default:
					break;
				}
			}
		} else {
			// Sliding window: the short-term reference with the smallest FrameNumWrap goes once the DPB is full.
			const size_t max = std::max<uint32_t>(sps.maxNumRefFrames, 1);
			while (refs_.size() >= max) {
				auto oldest = refs_.end();
				for (auto it = refs_.begin(); it != refs_.end(); ++it)
					if (!it->longTerm && (oldest == refs_.end() || picNum(sps, *it, s.frameNum) < picNum(sps, *oldest, s.frameNum)))
						oldest = it;
				if (oldest == refs_.end())
					break;
				refs_.erase(oldest);
			}
		}
		if (mmco5) {   // 8.2.1: the picture counts as frame_num 0 and its POCs start again
			const int32_t temp = std::min(cur.poc[0], cur.poc[1]);
			cur.poc[0] -= temp;
			cur.poc[1] -= temp;
			cur.frameNum = 0;
		}
		refs_.push_back(cur);
		if (sps.pocType == 0) {   // the previous reference picture's, for the next picture's POC
			prevPocMsb_ = mmco5 ? 0 : curPocMsb_;
			prevPocLsb_ = mmco5 ? cur.poc[0] : int32_t(s.pocLsb);
		}
	}
	prevHadMmco5_ = mmco5;
	prevFrameNumOffset_ = frameNumOffset_;
	prevFrameNum_ = mmco5 ? 0 : s.frameNum;
	havePrev_ = true;
}

} // namespace h264
