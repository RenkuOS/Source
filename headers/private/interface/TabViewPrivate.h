/*
 * Copyright 2015, Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Augustin Cavalier <waddlesplash>
 */
#ifndef TABVIEW_PRIVATE_H
#define TABVIEW_PRIVATE_H


#include <string.h>

#include <TabView.h>


class BTab::Private {
public:
								Private(BTab* tab)
									:
									fTab(tab)
								{
								}

			void				SetTabView(BTabView* tabView)
									{ fTab->fTabView = tabView; }
			BTabView*			TabView() const
									{ return fTab->fTabView; }

			// The tab view keeps its own state in the reserved fields: the
			// size the tab's view had when it was added, and whether it
			// gave the view that size as its minimum.
			bool				HasAddedSize() const
									{ return (fTab->_reserved[0]
										& kAddedSize) != 0; }
			BSize				AddedSize() const
									{
										BSize size;
										memcpy(&size.width,
											&fTab->_reserved[1],
											sizeof(float));
										memcpy(&size.height,
											&fTab->_reserved[2],
											sizeof(float));
										return size;
									}
			void				SetAddedSize(BSize size)
									{
										memcpy(&fTab->_reserved[1],
											&size.width, sizeof(float));
										memcpy(&fTab->_reserved[2],
											&size.height, sizeof(float));
										fTab->_reserved[0] |= kAddedSize;
									}
			bool				HasFixedMinSize() const
									{ return (fTab->_reserved[0]
										& kFixedMinSize) != 0; }
			void				SetHasFixedMinSize(bool fixed)
									{
										if (fixed)
											fTab->_reserved[0]
												|= kFixedMinSize;
										else
											fTab->_reserved[0]
												&= ~kFixedMinSize;
									}
			void				ClearState()
									{ fTab->_reserved[0] = 0; }

private:
	static	const uint32		kAddedSize = 0x01;
	static	const uint32		kFixedMinSize = 0x02;

			BTab* fTab;
};


#endif	/* TABVIEW_PRIVATE_H */
